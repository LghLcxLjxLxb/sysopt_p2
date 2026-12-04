#pragma once

#include <ctime>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <cstdint>

enum class LogLevel { INFO, DEBUG, WARNING, ERROR, FATAL };

// Current log level - can be changed at runtime
static LogLevel currentLogLevel = LogLevel::INFO;

// Set the current log level
inline void setLogLevel(LogLevel level) { currentLogLevel = level; }

// Get current timestamp as string
inline std::string getTimestamp() {
    std::time_t now = std::time(nullptr);
    char timestamp[20];
    std::strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S", std::localtime(&now));
    return timestamp;
}

// Convert LogLevel to string
inline const char *logLevelToString(LogLevel level) {
    switch (level) {
        case LogLevel::INFO:
            return "INFO";
        case LogLevel::DEBUG:
            return "DEBUG";
        case LogLevel::WARNING:
            return "WARNING";
        case LogLevel::ERROR:
            return "ERROR";
        case LogLevel::FATAL:
            return "FATAL";
        default:
            return "UNKNOWN";
    }
}

// Log message with level
inline void log(LogLevel level, const std::string &message, const char *file, int line) {
    if (level >= currentLogLevel) {
        std::stringstream ss;
        ss << "[XOBO][" << logLevelToString(level) << "] " << getTimestamp() << " " << file << ":" << line << " - "
           << message;

        if (level >= LogLevel::ERROR) {
            std::cerr << ss.str() << std::endl;
        } else {
            std::cout << ss.str() << std::endl;
        }
    }
}

// Logging macros
#define XOBO_INFO(message)                                 \
    do {                                                   \
        std::stringstream ss;                              \
        ss << message;                                     \
        log(LogLevel::INFO, ss.str(), __FILE__, __LINE__); \
    } while (0)

#define XOBO_DEBUG(message)                                 \
    do {                                                    \
        std::stringstream ss;                               \
        ss << message;                                      \
        log(LogLevel::DEBUG, ss.str(), __FILE__, __LINE__); \
    } while (0)

#define XOBO_WARNING(message)                                 \
    do {                                                      \
        std::stringstream ss;                                 \
        ss << message;                                        \
        log(LogLevel::WARNING, ss.str(), __FILE__, __LINE__); \
    } while (0)

#define XOBO_ERROR(message)                                 \
    do {                                                    \
        std::stringstream ss;                               \
        ss << message;                                      \
        log(LogLevel::ERROR, ss.str(), __FILE__, __LINE__); \
    } while (0)

#define XOBO_FATAL(message)                                 \
    do {                                                    \
        std::stringstream ss;                               \
        ss << message;                                      \
        log(LogLevel::FATAL, ss.str(), __FILE__, __LINE__); \
    } while (0)

namespace xobo::utils {

std::vector<std::string> split_string(const std::string &s);

std::vector<char *> make_exec_args(const std::vector<std::string> &args);

uint64_t hex_to_uint64(std::string_view hex);

long convert_str_2_int(std::string str);

std::vector<std::string> split_line(std::string str);

uint64_t convert_hex_str_to_u64(std::string_view hex_str);

std::vector<uint8_t> convert_long_2_vec_uint8(long input);

bool is_number(const std::string &s);

std::vector<std::string> split(const std::string &s, char delimiter);

uint64_t parse_hex(const std::string &str);

std::string to_hex(uint64_t value);

bool is_hex(const std::string &s);

std::string convert_long_2_hex_string(long num);

std::string convert_uint8_2_str(uint8_t value);

uint8_t convert_str_2_uint8(const std::string &str);

std::vector<uint8_t> convert_uint32_2_vec_uint8(uint32_t input);

std::vector<uint8_t> convert_uint64_2_vec_uint8(uint64_t input);

std::vector<uint8_t> compute_call_instruction(uint32_t target_address, uint32_t instruction_address);

long convert_str_2_long(std::string str);

}  // namespace xobo::utils
