// Word counting: see word_count.adr.
#include <cstdio>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

constexpr long N = 1000000;
constexpr long VOCABULARY = 50000;

int main() {
    std::vector<std::string> ws;
    long seed = 7;
    for (long i = 0; i < N; ++i) {
        seed = (seed * 1103515245 + 12345) % 2147483648;
        ws.push_back("w" + std::to_string(seed % VOCABULARY));
    }
    std::unordered_map<std::string, long> counts;
    for (const std::string& w : ws) ++counts[w];
    std::map<std::string, long> sorted;
    for (const std::string& w : ws) ++sorted[w];
    long most = 0;
    for (const auto& [w, c] : counts)
        if (c > most) most = c;
    bool same = counts.size() == sorted.size();
    for (const auto& [w, c] : sorted) {
        auto it = counts.find(w);
        same = same && it != counts.end() && it->second == c;
    }
    std::printf("%zu %zu %ld %s %s %s\n", counts.size(), sorted.size(), most, sorted.begin()->first.c_str(),
                sorted.rbegin()->first.c_str(), same ? "true" : "false");
}
