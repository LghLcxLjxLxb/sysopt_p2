#include "xobo/Core/WriteFiles.hpp"
#include <iostream>
#include <fstream>
#include <unordered_set>
#include <cstring>
#include <memory>
#include <elf.h>
#include <gelf.h>
#include <libelf.h>
#include <fcntl.h>
#include <unistd.h>
#include <cassert>
#include <sstream>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <sys/user.h>
#include <sys/uio.h>
#include <sys/procfs.h>

namespace xobo {

// Global variables to store state
static std::vector<uint8_t> FILE_BYTES;
static std::vector<std::pair<long, long>> ELF_SECTIONS; // (section_address, section_file_offset)
static std::unordered_map<long, GElf_Sym> ELF_SYMBOLS;
static std::unordered_map<std::string, LibraryInfo> lib_info;
static std::unordered_map<std::string, LibSymbol> lib_symbol_map;
static std::unordered_map<uint64_t, RelocSymbol> reloc_map;
static std::vector<VTableInfo> vtables;

// Helper function to read file into vector
static std::vector<uint8_t> readFile(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    return std::vector<uint8_t>(
        std::istreambuf_iterator<char>(file),
        std::istreambuf_iterator<char>()
    );
}

bool init(const std::string& bolted_bin_path) {
    if (!ELF_SECTIONS.empty()) {
        // initialization already done!
        return true;
    }

    FILE_BYTES = readFile(bolted_bin_path);
    
    // Initialize libelf
    if (elf_version(EV_CURRENT) == EV_NONE) {
        std::cerr << "Failed to initialize libelf" << std::endl;
        return false;
    }

    // Open the ELF file
    int fd = open(bolted_bin_path.c_str(), O_RDONLY, 0);
    if (fd < 0) {
        std::cerr << "Failed to open file" << std::endl;
        return false;
    }

    Elf* elf = elf_begin(fd, ELF_C_READ, nullptr);
    if (!elf) {
        std::cerr << "Failed to open ELF file" << std::endl;
        close(fd);
        return false;
    }

    // Get section headers
    size_t shstrndx;
    if (elf_getshstrndx(elf, &shstrndx) != 0) {
        std::cerr << "Failed to get section header string index" << std::endl;
        elf_end(elf);
        close(fd);
        return false;
    }

    Elf_Scn* scn = nullptr;
    while ((scn = elf_nextscn(elf, scn)) != nullptr) {
        GElf_Shdr shdr;
        if (gelf_getshdr(scn, &shdr) != &shdr) {
            continue;
        }

        ELF_SECTIONS.push_back({static_cast<long>(shdr.sh_addr), static_cast<long>(shdr.sh_offset)});

    }

    // Get symbols
    Elf_Scn* symscn = nullptr;
    while ((symscn = elf_nextscn(elf, symscn)) != nullptr) {
        GElf_Shdr shdr;
        if (gelf_getshdr(symscn, &shdr) != &shdr) {
            continue;
        }

        if (shdr.sh_type != SHT_SYMTAB && shdr.sh_type != SHT_DYNSYM) {
            continue;
        }

        Elf_Data* data = elf_getdata(symscn, nullptr);
        if (!data) {
            continue;
        }

        size_t count = shdr.sh_size / shdr.sh_entsize;
        for (size_t i = 0; i < count; i++) {
            GElf_Sym sym;
            if (gelf_getsym(data, i, &sym) != &sym) {
                continue;
            }

            if (GELF_ST_TYPE(sym.st_info) == STT_FUNC) {
                ELF_SYMBOLS[static_cast<long>(sym.st_value)] = sym;
            }
        }
    }

    elf_end(elf);
    close(fd);
    return true;
}

std::string extractFileName(const std::string &path) {
    size_t pos = path.find_last_of("/\\");
    return (pos != std::string::npos) ? path.substr(pos + 1) : path;
}

void parse_proc_maps(const std::string& pid) {
    std::ifstream maps("/proc/" + pid + "/maps");
    if (!maps.is_open()) {
        std::cerr << "[ERROR] Failed to open /proc/" + pid + "/maps" << std::endl;
        return;
    }

    std::string line;
    int lib_count = 0;
    while (std::getline(maps, line)) {
        if (line.find(".so") != std::string::npos) {
            std::istringstream iss(line);
            uint64_t start, end;
            char dash;
            char perms[5];
            std::string path;

            if (!(iss >> std::hex >> start)) continue;
            if (!(iss >> dash) || dash != '-') continue;
            if (!(iss >> std::hex >> end)) continue;
            if (!(iss >> perms)) continue;

            std::string rest;
            std::getline(iss >> std::ws, rest);
            path = rest.substr(rest.find_last_of(' ') + 1);
            std::string name = extractFileName(path);

            if (lib_info.find(name) == lib_info.end()) {
                lib_info[name] = {path, start};
                lib_count++;
            }
        }
    }
}

void get_symbols_from_libs() {
    elf_version(EV_CURRENT);

    for (const auto& [lib_name, lib] : lib_info) {
        std::string lib_path = lib.path;

        int fd = open(lib_path.c_str(), O_RDONLY);
        if (fd == -1) {
            std::cerr << "[ERROR] cannot open lib: " << lib_path << std::endl;
            continue;
        }

        Elf *elf = elf_begin(fd, ELF_C_READ, nullptr);
        if (!elf) {
            std::cerr << "[ERROR] ELF open failed: " << elf_errmsg(elf_errno()) << std::endl;
            close(fd);
            continue;
        }

        int sym_count = 0;
        Elf_Scn *scn = nullptr;
        while ((scn = elf_nextscn(elf, scn)) != nullptr) {
            GElf_Shdr shdr;
            if (gelf_getshdr(scn, &shdr) != &shdr) {
                std::cerr << "[ERROR] get section header failed: " << elf_errmsg(elf_errno()) << std::endl;
                continue;
            }

            if (shdr.sh_type != SHT_DYNSYM) continue;

            Elf_Data *data = elf_getdata(scn, nullptr);
            if (!data) {
                std::cerr << "[ERROR] cannot read symbols" << std::endl;
                continue;
            }

            size_t num_syms = shdr.sh_size / shdr.sh_entsize;
            std::vector<GElf_Sym> symbolsOfLib(num_syms);
            for (size_t i = 0; i < num_syms; ++i) {
                if (gelf_getsym(data, i, &symbolsOfLib[i]) != &symbolsOfLib[i]) {
                    std::cerr << "[ERROR] read symbol failed: " << elf_errmsg(elf_errno()) << std::endl;
                    continue;
                }
            }

            for (size_t i = 0; i < num_syms; ++i) {
                const GElf_Sym &sym = symbolsOfLib[i];
                const char *full_name = elf_strptr(elf, shdr.sh_link, sym.st_name);
                if (!full_name || sym.st_shndx == SHN_UNDEF) continue;
                const char *version_sep = strchr(full_name, '@');
                std::string name(version_sep ? std::string(full_name, version_sep - full_name) : full_name);

                if (name.find("_Z") != 0) continue;
                size_t size = sym.st_size;
                if (size == 0 && i + 1 < num_syms) {
                    const GElf_Sym &next_sym = symbolsOfLib[i + 1];
                    if (next_sym.st_value > sym.st_value) {
                        size = next_sym.st_value - sym.st_value;
                    }
                }
                lib_symbol_map[name] = {lib_name, sym.st_value, size};
                sym_count++;
            }
        }
        elf_end(elf);
        close(fd);
    }
}

bool is_dynsym_section(Elf_Scn *scn, GElf_Shdr &shdr) {
    return (shdr.sh_type == SHT_DYNSYM);
}

bool is_rela_dyn_section(Elf *elf, size_t shstrndx, Elf_Scn *scn, GElf_Shdr &shdr) {
    return (shdr.sh_type == SHT_RELA && strcmp(elf_strptr(elf, shstrndx, shdr.sh_name), ".rela.dyn") == 0);
}

int extract_dynamic_symbols(const std::string& file_path) {
    elf_version(EV_CURRENT);
    int fd = open(file_path.c_str(), O_RDONLY);
    if (fd < 0) {
        std::cerr << "[ERROR] Failed to open file: " << file_path << std::endl;
        return 1;
    }

    Elf *elf = elf_begin(fd, ELF_C_READ, nullptr);
    if (!elf) {
        std::cerr << "[ERROR] Failed to initialize ELF parser" << std::endl;
        close(fd);
        return 1;
    }

    size_t shstrndx;
    if (elf_getshdrstrndx(elf, &shstrndx) != 0) {
        std::cerr << "[ERROR] Failed to get section header string index" << std::endl;
        elf_end(elf);
        close(fd);
        return 1;
    }

    Elf_Scn *scn = nullptr;
    Elf_Scn *dynsym_scn = nullptr;
    Elf_Scn *rela_dyn_scn = nullptr;

    while ((scn = elf_nextscn(elf, scn)) != nullptr) {
        GElf_Shdr shdr;
        if (gelf_getshdr(scn, &shdr) != &shdr) continue;

        if (is_dynsym_section(scn, shdr)) {
            dynsym_scn = scn;
        } else if (is_rela_dyn_section(elf, shstrndx, scn, shdr)) {
            rela_dyn_scn = scn;
        }
    }

    if (!dynsym_scn || !rela_dyn_scn) {
        std::cerr << "[ERROR] Failed to find .dynsym or .rela.dyn sections!" << std::endl;
        elf_end(elf);
        close(fd);
        return 1;
    }

    GElf_Shdr dynsym_shdr;
    gelf_getshdr(dynsym_scn, &dynsym_shdr);
    Elf_Data *dynsym_data = elf_getdata(dynsym_scn, nullptr);
    size_t num_symbols = dynsym_shdr.sh_size / dynsym_shdr.sh_entsize;

    std::vector<GElf_Sym> dynsyms;
    for (size_t i = 0; i < num_symbols; i++) {
        GElf_Sym sym;
        gelf_getsym(dynsym_data, i, &sym);
        dynsyms.push_back(sym);
    }

    GElf_Shdr rela_dyn_shdr;
    gelf_getshdr(rela_dyn_scn, &rela_dyn_shdr);
    Elf_Data *rela_data = elf_getdata(rela_dyn_scn, nullptr);
    size_t num_rela = rela_dyn_shdr.sh_size / rela_dyn_shdr.sh_entsize;

    int reloc_count = 0;
    for (size_t i = 0; i < num_rela; i++) {
        GElf_Rela rela;
        gelf_getrela(rela_data, i, &rela);

        uint32_t sym_idx = GELF_R_SYM(rela.r_info);
        if (sym_idx >= dynsyms.size()) {
            std::cerr << "[ERROR] Invalid symbol index: " << sym_idx << std::endl;
            continue;
        }

        GElf_Sym &sym = dynsyms[sym_idx];
        const char *sym_name = elf_strptr(elf, dynsym_shdr.sh_link, sym.st_name);
        if (!sym_name || sym_name[0] != '_' || sym_name[1] != 'Z') continue;

        reloc_map[rela.r_offset] = {
            sym_name,
            rela.r_offset,
            GELF_R_TYPE(rela.r_info),
            rela.r_addend
        };
        reloc_count++;
    }

    elf_end(elf);
    close(fd);
    return 0;
}

void parse_vtable_entries(Elf *elf, VTableInfo &vtable) {
    int elf_class = gelf_getclass(elf);
    size_t ptr_size = (elf_class == ELFCLASS32) ? 4 : 8;
    const uint8_t *data_ptr = vtable.raw_data.data();
    size_t data_size = vtable.raw_data.size();

    size_t offset = 0;
    size_t max_entries = data_size / ptr_size;

    int entry_count = 0;
    int reloc_count = 0;
    for (size_t i = 0; i < max_entries; ++i) {
        GElf_Addr entry_content = 0;
        if (elf_class == ELFCLASS32) {
            entry_content = *reinterpret_cast<const uint32_t *>(data_ptr + i * ptr_size);
        } else {
            entry_content = *reinterpret_cast<const uint64_t *>(data_ptr + i * ptr_size);
        }
        const GElf_Addr entry_addr = vtable.address + i * ptr_size;
        VTableEntry entry;
        entry.content = entry_content;
        entry.base_address = entry_addr;
        entry.is_dynamic = false;
        entry.symbol_name.clear();
        entry.reloc_type.clear();

        // Find all relocations for this address
        std::vector<std::pair<RelocSymbol, LibSymbol>> relocs;
        for (const auto& [reloc_addr, reloc] : reloc_map) {
            if (reloc_addr == entry_addr) { // 有些entry对应的虚函数地址是动态库函数地址
                auto sym_it = lib_symbol_map.find(reloc.name);
                if (sym_it != lib_symbol_map.end()) {
                    relocs.push_back({reloc, sym_it->second});
                }
            }
        }

        if (!relocs.empty()) {
            // Find the first non-versioned symbol, or use the first one if all are versioned
            const auto& [reloc, sym] = [&]() -> const auto& {
                for (const auto& r : relocs) {
                    if (r.first.name.find('@') == std::string::npos) {
                        return r;
                    }
                }
                return relocs[0];
            }();

            entry.symbol_name = reloc.name;
            entry.reloc_type = std::to_string(reloc.type);
            entry.is_dynamic = true;

            switch (reloc.type) { // xobo根据relocation类型修正；bolt的relocation只知道这个entry指向某个动态符号，但真正运行时要等目标进程启动后，结合动态库加载基址才能确定    
                case R_X86_64_64:  // R_X86_64_64 = 1
                    entry.content = lib_info[sym.lib_name].base_address + sym.offset + reloc.addend;
                    break;
                case R_X86_64_GLOB_DAT:  // R_X86_64_GLOB_DAT = 6
                    entry.content = lib_info[sym.lib_name].base_address + sym.offset;   
                    break;
                default:
                    break;
            }
            reloc_count++;
        }

        vtable.entries.push_back(entry);
        offset += ptr_size;
        entry_count++;
    }
}

std::vector<Vtable> get_vtables(const std::string& bolted_bin_path, pid_t pid) {
    if (!init(bolted_bin_path)) { // 读取整个bolted binary；遍历ELF section，记录sec地址和文件偏移；遍历符号表，记录函数符号
        std::cerr << "[ERROR] Failed to initialize" << std::endl;
        return {};
    }

    // 处理动态relocation
    parse_proc_maps(std::to_string(pid));// 找到当前进程加载的.so，即动态库文件名→动态库运行时base address
    get_symbols_from_libs(); // 再打开这些动态库（基于前面的addr），读取.dynsym，记录C++符号 lib_symbol_map[name] = {lib_name, sym.st_value, size}
    extract_dynamic_symbols(bolted_bin_path); // 如果bolted binary的vtable entry里有对动态库函数的relocation，xobo就可以算出它在目标进程中的真实运行时地址？？？

    std::vector<Vtable> result;
    int fd = open(bolted_bin_path.c_str(), O_RDONLY);
    if (fd < 0) {
        std::cerr << "[ERROR] Failed to open file: " << bolted_bin_path << std::endl;
        return result;
    }
    Elf *elf = elf_begin(fd, ELF_C_READ, nullptr); // 打开BOLT后的binary
    if (!elf) {
        std::cerr << "ELF parsing failed: " << elf_errmsg(-1) << std::endl;
        close(fd);
        return result;
    }
    int vtable_count = 0;
    std::unordered_set<long> vtab_addrs; // 用于去重
    Elf_Scn *scn = nullptr;
    while ((scn = elf_nextscn(elf, scn)) != nullptr) {
        GElf_Shdr shdr;
        if (gelf_getshdr(scn, &shdr) != &shdr) continue;

        // 支持 SHT_SYMTAB 和 SHT_DYNSYM
        if (shdr.sh_type != SHT_SYMTAB && shdr.sh_type != SHT_DYNSYM) continue;

        Elf_Data *data = elf_getdata(scn, nullptr); // 得到当前section的data
        if (!data || !data->d_buf) continue;

        size_t count = shdr.sh_size / shdr.sh_entsize;
        // 遍历bolted binary的SHT_SYMTAB和SHT_DYNSYM，寻找符号名以_ZTV和_ZTC开头的符号
        for (size_t i = 0; i < count; ++i) {
            GElf_Sym sym;
            if (gelf_getsym(data, i, &sym) != &sym) continue;

            char *name = elf_strptr(elf, shdr.sh_link, sym.st_name); // 找符号名
            if (!name || (strncmp(name, "_ZTV", 4) != 0 && strncmp(name, "_ZTC", 4) != 0)) continue;
            // C++ vtable和construction vtable
            // Skip UND symbols
            if (sym.st_shndx == SHN_UNDEF) 
                continue;
            

            // 用 addr 去重
            if (vtab_addrs.find(sym.st_value) != vtab_addrs.end()) 
                continue;
            
            vtab_addrs.insert(sym.st_value);

            Elf_Scn *content_scn = elf_getscn(elf, sym.st_shndx);
            if (!content_scn) {
                std::cerr << "[ERROR] Failed to get content section for symbol: " << name << std::endl;
                continue;
            }

            GElf_Shdr content_shdr;
            if (gelf_getshdr(content_scn, &content_shdr) != &content_shdr) {
                std::cerr << "[ERROR] Failed to get content section header for symbol: " << name << std::endl;
                continue;
            }

            Elf_Data *content_data = elf_rawdata(content_scn, nullptr);
            if (!content_data || !content_data->d_buf) {
                std::cerr << "[ERROR] Failed to get content data for symbol: " << name << std::endl;
                continue;
            }

            const size_t offset = sym.st_value - content_shdr.sh_addr;
            if (offset + sym.st_size > content_shdr.sh_size) {
                std::cerr << "[ERROR] Symbol data out of bounds: " << name << std::endl;
                continue;
            }

            VTableInfo vtable;
            vtable.name = name;
            vtable.address = sym.st_value;
            vtable.size = sym.st_size;
            vtable.raw_data.resize(sym.st_size);
            memcpy(vtable.raw_data.data(), (char *)content_data->d_buf + offset, sym.st_size);
            // 从该符号所在的section中把vtable原始字节读出来
            parse_vtable_entries(elf, vtable);                

            Vtable vt;
            vt.addr = vtable.address;
            vt.contents.resize(vtable.entries.size() * 8);  // 每个条目8字节
            
            // 使用处理好的entries来构建虚拟表内容
            for (size_t j = 0; j < vtable.entries.size(); j++) {
                *reinterpret_cast<uint64_t*>(vt.contents.data() + j * 8) = vtable.entries[j].content;
            }

            result.push_back(std::move(vt));
            vtable_count++;
        }
    }

    elf_end(elf);
    close(fd);
    return result;
}

void process_vtables(const std::string& bolted_binary_path,
                    const std::string& target_pid,
                    const std::string& v_table_bin_path) {
    auto vtabs = get_vtables(bolted_binary_path, std::stoi(target_pid));
    
    std::ofstream out(v_table_bin_path, std::ios::binary);
    for (const auto& vt : vtabs) {
        long addr_le = vt.addr;
        long size_le = vt.contents.size();
        
        out.write(reinterpret_cast<const char*>(&addr_le), sizeof(addr_le));
        out.write(reinterpret_cast<const char*>(&size_le), sizeof(size_le));
        out.write(reinterpret_cast<const char*>(vt.contents.data()), vt.contents.size());
    }
}

void write_functions(const char* bolted_binary_path,
                    const char* output_file_path,
                    const long* addrs,
                    long num_addrs) {
    if (!init(bolted_binary_path)) {
        return;
    }

    std::ofstream out(output_file_path, std::ios::binary);
    
    for (long i = 0; i < num_addrs; i++) {
        long addr = addrs[i];
        if (ELF_SYMBOLS.find(addr) == ELF_SYMBOLS.end()) {
            std::cout << "ERROR: couldn't find symbol for function address 0x" 
                      << std::hex << addr << std::dec << std::endl;
            continue;
        }

        const auto& sym = ELF_SYMBOLS[addr];
        size_t section_idx = sym.st_shndx;
        auto [base_section_addr, base_file_offset] = ELF_SECTIONS[section_idx];
        
        size_t sym_offset = sym.st_value - base_section_addr;
        size_t file_offset_start = base_file_offset + sym_offset;
        
        const uint8_t* bytes = &FILE_BYTES[file_offset_start];
        size_t size = sym.st_size;

        long addr_le = addr;
        long size_le = size;
        
        out.write(reinterpret_cast<const char*>(&addr_le), sizeof(addr_le));
        out.write(reinterpret_cast<const char*>(&size_le), sizeof(size_le));
        out.write(reinterpret_cast<const char*>(bytes), size);
    }
}
}  // namespace xobo 