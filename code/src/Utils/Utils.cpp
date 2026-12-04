#include "xobo/Utils/Utils.hpp"

#include <algorithm>
#include <charconv>
#include <iterator>

namespace xobo {}
std::vector<std::string> xobo::utils::split_string(const std::string &s) {
    std::istringstream iss(s);
    return {std::istream_iterator<std::string>{iss}, std::istream_iterator<std::string>{}};
}

std::vector<char *> xobo::utils::make_exec_args(const std::vector<std::string> &args) {
    std::vector<char *> argv;
    for (const auto &arg : args) {
        argv.push_back(const_cast<char *>(arg.c_str()));
    }
    argv.push_back(nullptr);
    return argv;
}

uint64_t xobo::utils::hex_to_uint64(std::string_view hex) { return std::stoull(hex.data(), nullptr, 16); }

long xobo::utils::convert_str_2_int(std::string str) {
    long result = 0;
    for (unsigned i = 0; i < str.size(); i++) {
        result += str[i] - '0';
        if (i != str.size() - 1) {
            result = result * 10;
        }
    }
    return result;
}

// std::vector<std::string_view> xobo::utils::split_line(std::string_view line) {
//     std::vector<std::string_view> tokens;
//     size_t start = 0;
//     while (true) {
//         while (start < line.size() && line[start] == ' ') ++start;
//         if (start >= line.size()) break;
//         size_t end = line.find(' ', start);
//         if (end == std::string_view::npos) {
//             tokens.push_back(line.substr(start));
//             break;
//         }
//         tokens.push_back(line.substr(start, end - start));
//         start = end + 1;
//     }

//     return tokens;
// }
std::vector<std::string> xobo::utils::split_line(std::string str){
   std::vector<std::string> words;
   std::stringstream ss(str);
   std::string tmp;
   while (ss >> tmp ){
      words.push_back(tmp);
      tmp.clear();
   }
   return words;
}

uint64_t xobo::utils::convert_hex_str_to_u64(std::string_view hex_str) {
    uint64_t value;
    const auto *begin = hex_str.data();
    const auto *end = begin + hex_str.size();

    if (hex_str.size() > 2 && hex_str[0] == '0' && (hex_str[1] == 'x' || hex_str[1] == 'X')) {
        begin += 2;
    }

    auto [ptr, ec] = std::from_chars(begin, end, value, 16);
    if (ec != std::errc() || ptr != end) {
        throw std::invalid_argument("Invalid hex string: " + std::string(hex_str));
    }

    return value;
}

std::vector<uint8_t> xobo::utils::convert_long_2_vec_uint8(long input) {
    std::vector<uint8_t> tmp;
    long divisor = 256*256*256;
    long input_ = input;
    long tmp1;
    for (int i=0 ; i<4; i++){
        tmp1 = input_/divisor;
        input_ = input_%divisor;
        tmp.push_back((uint8_t)tmp1);
        divisor /= 256;
    }
    std::vector<uint8_t> result;
    for (int i=3 ; i>=0; i--){
        result.push_back(tmp[i]);
    }
    return result;
    // std::vector<uint8_t> result(sizeof(long));
    // for (std::size_t i = 0; i < sizeof(long); ++i) {
    //     result[sizeof(long) - 1 - i] = static_cast<uint8_t>(input & 0xFF);
    //     input >>= 8;
    // }
    // return result;
}

bool xobo::utils::is_number(const std::string &word) {
    return std::all_of(word.begin(), word.end(), [](char c) { return c >= '0' && c <= '9'; });
}

std::vector<std::string> xobo::utils::split(const std::string &s, char delimiter) {
    std::vector<std::string> tokens;
    std::string token;
    std::istringstream iss(s);
    while (getline(iss, token, delimiter)) {
        if (!token.empty()) tokens.push_back(token);
    }
    return tokens;
}

uint64_t xobo::utils::parse_hex(const std::string &str) { return std::stoull(str, nullptr, 16); }

std::string xobo::utils::to_hex(uint64_t value) {
    std::stringstream ss;
    ss << std::hex << value;
    return ss.str();
}

bool xobo::utils::is_hex(const std::string &s) {
    return s.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
}

std::string xobo::utils::convert_long_2_hex_string(long num) {
    std::string result(2 * sizeof(long), '0');
    auto [ptr, ec] = std::to_chars(result.data(), result.data() + result.size(), num, 16);
    if (ec == std::errc()) {
        result.resize(ptr - result.data());
    }
    return result;
}

std::string xobo::utils::convert_uint8_2_str(uint8_t value) {
    char buffer[3];
    snprintf(buffer, sizeof(buffer), "%02x", value);
    return buffer;
}

uint8_t xobo::utils::convert_str_2_uint8(const std::string &str) {
    if (str.length() != 2) {
        throw std::invalid_argument("Hex string must be exactly 2 characters");
    }

    const char c1 = str[0];
    const char c2 = str[1];

    auto is_hex_digit = [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    };

    if (!is_hex_digit(c1) || !is_hex_digit(c2)) {
        throw std::invalid_argument("Invalid hex characters: " + str);
    }

    auto char_to_value = [](char c) -> uint8_t {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return 0;
    };

    return (char_to_value(c1) << 4) | char_to_value(c2);
}

std::vector<uint8_t> xobo::utils::convert_uint32_2_vec_uint8(uint32_t input){
    std::vector<uint8_t> result;
    uint8_t tmp;
    for (int i = 3; i >=0; i--)
    {
       int offset=i*8;
       tmp =(input >> offset)&0xFF;
       result.push_back(tmp);
    }
    return result;
}

std::vector<uint8_t> xobo::utils::convert_uint64_2_vec_uint8(uint64_t input) {
    std::vector<uint8_t> result;
    uint8_t tmp;
    for (int i = 7; i >= 0; i--) {
        int offset = i * 8;
        tmp = (input >> offset) & 0xFF;
        result.push_back(tmp);
    }
    return result;
}

std::vector<uint8_t> xobo::utils::compute_call_instruction(uint32_t target_address, uint32_t instruction_address) {
    std::vector<uint8_t> result;
    result.push_back(0xE8); // CALL rel32 opcode
    int32_t rel = (int32_t)target_address - ((int32_t)instruction_address + 5);
    for (int i = 0; i < 4; ++i) {
        result.push_back((rel >> (8 * i)) & 0xFF);
    }
    return result;
}


long xobo::utils::convert_str_2_long(std::string str){
   long result = 0;
   for (unsigned i=0; i<str.size(); i++){
      if ((str[i]>='a')&&(str[i]<='f')){
         result += str[i] -'a'+10;
      }
      else if ((str[i]>='0')&&(str[i]<='9')){
         result += str[i] - '0';
      }
      if (i!=str.size()-1){
         result = result * 16;
      }
   }
   return result;
}