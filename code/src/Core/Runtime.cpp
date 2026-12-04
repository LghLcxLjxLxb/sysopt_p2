#include "xobo/Core/Runtime.hpp"
#include "xobo/Core/ConfigPath.hpp"
#include "xobo/Utils/Utils.hpp"

#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sstream>
#include <vector>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace xobo {

RuntimeEnvironment::RuntimeEnvironment() {
    load_config();
    load_preload_lib();
    init_path();
}

void RuntimeEnvironment::create_target_server_process() {
    std::string cmd = "";
    if (const std::string core_params = getValue<std::string>("generals.bind_core", ""); !core_params.empty()) {
        cmd = getValue<std::string>("binaries.taskset", "") + " -c " + core_params + " " + cmd;
    }
    if (const std::string numa_params = getValue<std::string>("generals.bind_numa", ""); !numa_params.empty()) {
        cmd = getValue<std::string>("binaries.numactl", "") + " " + numa_params + " " + cmd;
    }
    cmd = cmd + " " + "env" + " " + "LD_PRELOAD=" + preload_lib_ + " " + getValue<std::string>("commands.server_cmd", "");
#ifdef DEBUG_INFO
    XOBO_INFO("Running target server command: " + cmd);
#endif
    // Parse command into tokens, handle simple redirection '>' and optional '2>&1'
    std::istringstream iss(cmd);
    std::vector<std::string> tokens;
    std::string token;
    while (iss >> token) tokens.push_back(token);

    std::string out_path;
    bool redirect_found = false;
    // find '>' token and capture the next token as path
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (tokens[i] == ">" && i + 1 < tokens.size()) {
            out_path = tokens[i + 1];
            redirect_found = true;
            // erase '>' and the path (and possibly a following '2>&1') from tokens
            tokens.erase(tokens.begin() + i, tokens.begin() + i + 2);
            if (i < tokens.size() && tokens[i] == "2>&1") {
                tokens.erase(tokens.begin() + i);
            }
            break;
        }
    }

    // build argv for execvp
    if (tokens.empty()) throw std::runtime_error("empty command to execute");
    std::vector<char *> argv;
    for (const auto &s : tokens) argv.push_back(strdup(s.c_str()));
    argv.push_back(nullptr);

    // If redirection requested, open the file and dup2 to stdout/stderr
    if (redirect_found && !out_path.empty()) {
        int fd = open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) {
            for (auto &arg : argv) free(arg);
            throw std::runtime_error("failed to open redirect file: " + out_path);
        }
        if (dup2(fd, STDOUT_FILENO) < 0 || dup2(fd, STDERR_FILENO) < 0) {
            close(fd);
            for (auto &arg : argv) free(arg);
            throw std::runtime_error("failed to redirect stdout/stderr");
        }
        close(fd);
    }

    if (execvp(argv[0], argv.data()) == -1) {
        for (auto &arg : argv) free(arg);
        throw std::runtime_error("failed to execute command: " + cmd);
    }
}

void RuntimeEnvironment::parse_json(const nlohmann::json &j, const std::string &parent_key) {
    if (j.is_object()) {
        for (auto &[key, value] : j.items()) {
            std::string new_key = parent_key.empty() ? key : parent_key + "." + key;
            parse_json(value, new_key);
        }
    } else if (j.is_array()) {
        std::string array_values;
        for (const auto &item : j) {
            if (!array_values.empty()) {
                array_values.append(" ");
            }
            array_values.append(item.get<std::string>());
        }
        config_map[parent_key] = array_values;
    } else if (j.is_number()) {
        config_map[parent_key] = j.get<double>();
    } else if (j.is_boolean()) {
        config_map[parent_key] = j.get<bool>();
    } else if (j.is_string()) {
        config_map[parent_key] = j.get<std::string>();
    }
}

void RuntimeEnvironment::load_preload_lib() {
    preload_lib_ = getValue<std::string>("directories.lib", "") + "libReplacement.so";
}

void RuntimeEnvironment::load_config() {
    config_path_ = locate_config();
    try {
        std::ifstream ifs(config_path_);
        nlohmann::json config_ = nlohmann::json::parse(ifs);
        parse_json(config_, "");
        ifs.close();
    } catch (const nlohmann::json::exception &e) {
        throw std::runtime_error("failed to parse JSON: " + std::string(e.what()));
    }
}

std::filesystem::path RuntimeEnvironment::locate_config() const {
    const auto exe_path = std::filesystem::current_path() / "config.json"; 
    const auto src_path = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() / "config.json";
    return select_config_path(std::getenv("XOBO_CONFIG"), exe_path, src_path);
}

void RuntimeEnvironment::init_path() {
    std::string tmp_data_dir = getValue<std::string>("directories.tmp_data_dir", "");
    if (!tmp_data_dir.empty()) {
        std::filesystem::create_directories(tmp_data_dir);
    }
    const std::string results_dir =
        getValue<std::string>("directories.results_dir", "");
    if (!results_dir.empty()) {
        std::filesystem::create_directories(results_dir);
    }
    config_map["directories.tmp_file.perf_data"] = tmp_data_dir + "perf.data";
    config_map["directories.tmp_file.perf_fdata"] = tmp_data_dir + "perf.fdata";
    config_map["directories.tmp_file.perf_script"] = tmp_data_dir + "perf.script";
    config_map["directories.tmp_file.perf_script_sites"] = tmp_data_dir + "perf_script_sites.txt";
    config_map["directories.tmp_file.bolted_binary"] = tmp_data_dir + "server.bolted";
    config_map["directories.tmp_file.bolted_bin_info"] = tmp_data_dir + "BOLTed_bin_info.txt";
    config_map["directories.tmp_file.bolted_functions_bin"] = tmp_data_dir + "bolted_functions.bin";
    config_map["directories.tmp_file.vtable_bin"] = tmp_data_dir + "vtable.bin";
    config_map["directories.tmp_file.call_sites_bin"] = tmp_data_dir + "call_sites.bin";
    config_map["directories.tmp_file.unmoved_func_bin"] = tmp_data_dir + "unmoved_func.bin";
    config_map["directories.tmp_file.bolted_func_map_bin"] = tmp_data_dir + "bolted_func_map.bin"; // TODO
    config_map["directories.tmp_file.indirect_call_sites_bin"] = tmp_data_dir + "indirect_call_sites_all.bin"; // TODO
}

}  // namespace xobo
