#ifndef VTABLE_EXTRACTOR_HPP
#define VTABLE_EXTRACTOR_HPP

#include <vector>
#include <unordered_map>
#include <string>
#include <cstdint>
#include <elf.h>
#include <gelf.h>

namespace xobo {

struct LibraryInfo {
    std::string path;
    uint64_t base_address;
};

struct LibSymbol {
    std::string lib_name;
    uint64_t offset;
    size_t size;
};

struct RelocSymbol {
    std::string name;
    uint64_t offset;
    uint32_t type;
    int64_t addend;
};

struct VTableEntry {
    uint64_t content;
    uint64_t base_address;
    bool is_dynamic;
    std::string symbol_name;
    std::string reloc_type;
};

struct VTableInfo {
    std::string name;
    uint64_t address;
    size_t size;
    std::vector<uint8_t> raw_data;
    std::vector<VTableEntry> entries;
};

// Structure to represent a vtable
struct Vtable {
    long addr;  // where the vtable begins in the address space
    std::vector<uint8_t> contents;  // the binary contents of the vtable
};

// Initialize global data structures
bool init(const std::string& bolted_bin_path);

// Get all vtables from binary
std::vector<Vtable> get_vtables(const std::string& bolted_bin_path, pid_t pid = -1);

// Write vtables to output file
void write_vtable(const char* bolted_binary_path, const char* output_file_path);

// Write functions to output file
void write_functions(const char* bolted_binary_path,
                    const char* output_file_path,
                    const long* addrs,
                    long num_addrs);

// Process vtables with relocation information
void process_vtables(const std::string& bolted_binary_path,
                    const std::string& target_pid,
                    const std::string& v_table_bin_path);

}  // namespace xobo

#endif // VTABLE_EXTRACTOR_HPP