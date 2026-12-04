#pragma once

#include <cstdint>
#include <boost/serialization/serialization.hpp>

struct code_interval {
    uint64_t begin;   // inclusive
    uint64_t end;     // exclusive

    code_interval() : begin(0), end(0) {}
    code_interval(uint64_t b, uint64_t e) : begin(b), end(e) {}

private:
    friend class boost::serialization::access;

    template <class Archive>
    void serialize(Archive &ar, const unsigned int /*version*/) {
        ar & begin;
        ar & end;
    }
};