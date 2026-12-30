// Spectral norm: see spectral_norm.adr.
#include <cmath>
#include <cstdio>
#include <vector>

constexpr long N = 1000;

static double a(long i, long j) { return 1.0 / double((i + j) * (i + j + 1) / 2 + i + 1); }

static void times(const std::vector<double>& v, std::vector<double>& out) {
    for (long i = 0; i < N; ++i) {
        double s = 0.0;
        for (long j = 0; j < N; ++j) s += a(i, j) * v[j];
        out[i] = s;
    }
}

static void timesTransposed(const std::vector<double>& v, std::vector<double>& out) {
    for (long i = 0; i < N; ++i) {
        double s = 0.0;
        for (long j = 0; j < N; ++j) s += a(j, i) * v[j];
        out[i] = s;
    }
}

static void timesAtA(const std::vector<double>& v, std::vector<double>& out, std::vector<double>& tmp) {
    times(v, tmp);
    timesTransposed(tmp, out);
}

int main() {
    std::vector<double> u(N, 1.0), v(N, 0.0), tmp(N, 0.0);
    for (int k = 0; k < 10; ++k) {
        timesAtA(u, v, tmp);
        timesAtA(v, u, tmp);
    }
    double vbv = 0.0, vv = 0.0;
    for (long i = 0; i < N; ++i) {
        vbv += u[i] * v[i];
        vv += v[i] * v[i];
    }
    std::printf("%lld\n", (long long)std::floor(std::sqrt(vbv / vv) * 1e9));
}
