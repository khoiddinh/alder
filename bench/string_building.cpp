// String building: see string_building.adr.
#include <cstdio>
#include <string>

constexpr long N = 1000000;

int main() {
    std::string s;
    for (long i = 0; i < N; ++i) {
        s += std::to_string(i);
        s += ",";
    }
    long digits = 0;
    for (char c : s)
        if (c != ',') ++digits;
    std::printf("%zu %ld\n", s.size(), digits);
}
