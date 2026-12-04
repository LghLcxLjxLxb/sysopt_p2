#pragma once
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <unordered_map>
#include <variant>

namespace xobo {

class RuntimeEnvironment {
   public:
    static RuntimeEnvironment &instance() {
        static std::once_flag init_flag;
        static std::unique_ptr<RuntimeEnvironment> instance;

        std::call_once(init_flag, []() { instance.reset(new RuntimeEnvironment()); });
        return *instance;
    }

    // template <typename T> T getValue(const std::string& key, const T& default_value) const;

    template <typename T>
    T getValue(const std::string &key, const T &default_value) const {
        if (config_map.find(key) != config_map.end()) {
            try {
                return std::get<T>(config_map.at(key));
            } catch (const std::bad_variant_access &) {
                std::cerr << "Type mismatch for key: " << key << std::endl;
            }
        }
        return default_value;
    }

    void create_target_server_process();
    const std::filesystem::path &config_path() const { return config_path_; }

   private:
    std::string preload_lib_;
    std::filesystem::path config_path_;

    using ConfigValue = std::variant<std::string, double, bool>;
    std::unordered_map<std::string, ConfigValue> config_map;

    RuntimeEnvironment();
    void load_config();
    void load_preload_lib();
    std::filesystem::path locate_config() const;
    void init_path();
    void parse_json(const nlohmann::json &j, const std::string &parent_key);
};

}  // namespace xobo
