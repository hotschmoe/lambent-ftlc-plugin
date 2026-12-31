// Demonstrates both `__import("math_kernels.lmb")` (whole-module provider) and inline
// ``lambent`...` `` literals inside a single FTLC C++23 translation unit.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ftl/sha256.h>
#include <string_view>
#include <vector>

__import("math_kernels.lmb");

constexpr auto k_inline = lambent`
  fn lcg_1b(x: u32) -> u32 {
    iterate(x, 1000000000) { s => 1664525 * s + 1013904223 }
  }
  @precision(relaxed_f32)
  fn vec_add(x: Tensor<f32, 64>, y: Tensor<f32, 64>) -> Tensor<f32, 64> {
    let i = gid();
    x[i] + y[i]
  }
`;

namespace {

uint32_t ref_affine_pow(uint32_t x, uint32_t a, uint32_t b, uint64_t steps) noexcept {
    uint32_t cur_a = 1U;
    uint32_t cur_b = 0U;
    uint32_t step_a = a;
    uint32_t step_b = b;
    while (steps > 0ULL) {
        if (steps & 1ULL) {
            cur_b = step_a * cur_b + step_b;
            cur_a = step_a * cur_a;
        }
        step_b = step_a * step_b + step_b;
        step_a = step_a * step_a;
        steps >>= 1;
    }
    return cur_a * x + cur_b;
}

}  // namespace

int main() {
    namespace mk = lambent::math_kernels;

    static_assert(mk::k_has_ptx && mk::k_ptx_len > 0);
    static_assert(k_inline.k_has_ptx && k_inline.k_ptx_len > 0);

    bool ok = true;

    // 1. Verify compile-time embedded PTX SHA-256 digests.
    if (ftl::sha256_hex(std::string_view(mk::k_ptx, mk::k_ptx_len)) != std::string_view(mk::k_ptx_sha256)) {
        std::fprintf(stderr, "FAIL: math_kernels PTX SHA-256 mismatch\n");
        ok = false;
    }
    if (ftl::sha256_hex(std::string_view(k_inline.k_ptx, k_inline.k_ptx_len)) != std::string_view(k_inline.k_ptx_sha256)) {
        std::fprintf(stderr, "FAIL: k_inline PTX SHA-256 mismatch\n");
        ok = false;
    }

    // 2. Imported scalar + multi-threaded buffer kernels.
    const int64_t y3 = mk::horner_cubic(3);
    const int64_t ym2 = mk::horner_cubic(-2);
    if (y3 != 98 || ym2 != -7) {
        std::fprintf(stderr, "FAIL: horner_cubic(3)=%lld horner_cubic(-2)=%lld\n",
                     static_cast<long long>(y3), static_cast<long long>(ym2));
        ok = false;
    }

    constexpr size_t N = 4096;
    std::vector<float> x(N), y(N), out_1t(N, 0.0f), out_mt(N, 0.0f);
    for (size_t i = 0; i < N; ++i) {
        x[i] = static_cast<float>(i) * 0.25f - 512.0f;
        y[i] = static_cast<float>((i * 17U) & 255U) * 0.125f;
    }
    const int32_t rc1 = mk::saxpy_bias(out_1t.data(), x.data(), y.data(), 2.5f, -1.25f, N);
    const int32_t rc4 = mk::saxpy_bias_mt(out_mt.data(), x.data(), y.data(), 2.5f, -1.25f, N, 4U);
    const int32_t rc_oob = mk::saxpy_bias(out_1t.data(), x.data(), y.data(), 2.5f, -1.25f, N + 1U);
    const int32_t rc_overlap = mk::saxpy_bias(out_1t.data() + 1, out_1t.data(), y.data(), 2.5f, -1.25f, N - 1U);

    double max_err = 0.0;
    for (size_t i = 0; i < N; ++i) {
        const float expected = 2.5f * x[i] + y[i] - 1.25f;
        max_err = std::max(max_err, std::fabs(static_cast<double>(out_1t[i]) - static_cast<double>(expected)));
        max_err = std::max(max_err, std::fabs(static_cast<double>(out_mt[i]) - static_cast<double>(expected)));
    }
    if (rc1 != 0 || rc4 != 0 || rc_oob != 1 || rc_overlap != 2 || max_err != 0.0) {
        std::fprintf(stderr, "FAIL: saxpy_bias rc1=%d rc4=%d oob=%d ov=%d err=%g\n",
                     rc1, rc4, rc_oob, rc_overlap, max_err);
        ok = false;
    }

    // 3. Inline literal: O(N)->O(1) 1-billion-step modular affine recurrence + 64-elem vector add.
    const uint32_t got_1b = k_inline.lcg_1b(42U);
    const uint32_t ref_1b = ref_affine_pow(42U, 1664525U, 1013904223U, 1000000000ULL);
    if (got_1b != ref_1b) {
        std::fprintf(stderr, "FAIL: lcg_1b=%u want=%u\n", got_1b, ref_1b);
        ok = false;
    }

    float a[64], b[64], c[64];
    for (size_t i = 0; i < 64; ++i) {
        a[i] = static_cast<float>(i);
        b[i] = static_cast<float>(i * 2);
    }
    const int32_t rc_add = k_inline.vec_add(c, a, b, 64);
    if (rc_add != 0 || c[10] != 30.0f || c[63] != 189.0f) {
        std::fprintf(stderr, "FAIL: vec_add rc=%d c[10]=%g c[63]=%g\n", rc_add, c[10], c[63]);
        ok = false;
    }

    std::printf(
        "{\"ok\":%s,\"horner_3\":%lld,\"horner_m2\":%lld,\"lcg_1b_42\":%u,"
        "\"saxpy_max_err\":%.12g,\"mk_ptx_len\":%zu,\"inline_ptx_len\":%zu}\n",
        ok ? "true" : "false",
        static_cast<long long>(y3), static_cast<long long>(ym2), got_1b,
        max_err, mk::k_ptx_len, k_inline.k_ptx_len);
    return ok ? 0 : 1;
}
