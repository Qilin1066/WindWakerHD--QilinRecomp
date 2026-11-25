// The game's matrix library, natively.
//
// The game links the SDK's paired-single matrix library (a block of small
// functions from 028E91EC). Most are small enough that qilin lift copies them
// into their callers, where the compiler inlines them; the larger ones run as
// lifted code: each paired-single load and store byte-swapped through guest
// memory, and every register written back to the Cpu when they return. The
// matrix product is the most called of those (208 places). Here it is done
// natively with the same arithmetic in the same order: each product of two
// singles is exact in a double, and each sum is rounded to a single as
// ps_madd does with the host's floating point (QILIN_FAST_FP), so the results
// are the lifted code's, bit for bit (QILIN_NATIVE_MATH=check compares them).
#include "vecmath.hpp"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "qilin/rt/cpu.hpp"
#include "qilin/rt/system.hpp"

namespace windwaker {

namespace rt = qilin::rt;

namespace {

// The build the addresses are for (frame_rate.cpp's kBczpV0).
constexpr const char* kBczpV0 = "f9f461738949a09481dc1a31c01ad27db813c4c6058fdd7d015624a4146bbf0b";

// void PSMTXConcat(const Mtx a, const Mtx b, Mtx ab): ab = a b, 3x4 matrices
// of singles (rows of four), with b's implied fourth row (0, 0, 0, 1) taken
// from the library's constant pair (0, 1). Every input is read before any
// output is written, so ab may be a or b.
constexpr uint32_t kMtxConcat = 0x028E99C8u;
constexpr uint32_t kZeroOne = 0x101FCBB8u;

double load(uint32_t a) { return rt::fp::load_single(rt::peek32(a)); }
// A ps_mul or ps_madd's result: the double rounded to a single.
double single(double v) { return static_cast<double>(static_cast<float>(v)); }

void concat(uint32_t a, uint32_t b, uint32_t out[12]) {
    double A[12], B[12];
    for (uint32_t k = 0; k < 12; ++k) {
        A[k] = load(a + 4 * k);
        B[k] = load(b + 4 * k);
    }
    const double last[2] = {load(kZeroOne), load(kZeroOne + 4)};  // b's fourth row's columns 2 and 3
    for (int i = 0; i < 3; ++i) {
        const double* r = A + 4 * i;
        for (int j = 0; j < 4; ++j) {
            // The lifted code's order: a product, then two multiply-adds
            // (and a third for the columns the fourth row reaches).
            double x = single(B[j] * r[0]);
            x = single(B[4 + j] * r[1] + x);
            x = single(B[8 + j] * r[2] + x);
            if (j >= 2) x = single(last[j - 2] * r[3] + x);
            out[4 * i + j] = rt::fp::store_single_ftz(x);
        }
    }
}

// BOOL PSMTXInverse(const Mtx m, Mtx inv): FALSE (and inv untouched) when
// the determinant is zero; else the inverse, through fres's estimate of the
// determinant's reciprocal and one Newton step, as the library does it. All
// of m is read before inv is written.
constexpr uint32_t kMtxInverse = 0x028E9AACu;

double mul(double x, double y) { return single(x * y); }
double madd(double x, double y, double z) { return single(x * y + z); }   // ps_madd
double msub(double x, double y, double z) { return single(x * y - z); }   // ps_msub
double nmadd(double x, double y, double z) { return rt::fp::neg_unless_nan(madd(x, y, z)); }

bool inverse(uint32_t src, uint32_t out[12]) {
    double a[12];
    for (uint32_t k = 0; k < 12; ++k) a[k] = load(src + 4 * k);
    const double a00 = a[0], a01 = a[1], a02 = a[2], a03 = a[3], a10 = a[4], a11 = a[5], a12 = a[6], a13 = a[7];
    const double a20 = a[8], a21 = a[9], a22 = a[10], a23 = a[11];
    // The cofactors, each as the lifted code works it out.
    double f13 = msub(a11, a22, mul(a21, a12)), p13 = msub(a12, a20, mul(a22, a10));
    double f12 = msub(a21, a02, mul(a01, a22)), p12 = msub(a22, a00, mul(a02, a20));
    double f11 = msub(a01, a12, mul(a11, a02)), p11 = msub(a02, a10, mul(a12, a00));
    double f10 = msub(a10, a21, mul(a11, a20));
    double f9 = msub(a01, a20, mul(a00, a21));
    double f8 = msub(a00, a11, mul(a01, a10));
    const double det = madd(a20, f11, madd(a10, f12, mul(a00, f13)));
    const double zero = single(a02 - a02);
    if (rt::fp::compare(det, zero) == 2u) return false;  // equal: singular
    // 1/det: fres, then a Newton step (-(r (det r) - 2r)).
    double r = rt::fp::estimate_reciprocal(det);
    const double twice = single(r + r), dr = mul(det, r);
    r = rt::fp::neg_unless_nan(msub(r, dr, twice));
    f13 = mul(f13, r), p13 = mul(p13, r), f12 = mul(f12, r), p12 = mul(p12, r), f11 = mul(f11, r), p11 = mul(p11, r);
    f10 = mul(f10, r), f9 = mul(f9, r), f8 = mul(f8, r);
    // The translation column: -(the rotation's rows times m's).
    const double t0 = nmadd(f11, a23, madd(f12, a13, mul(f13, a03)));
    const double t1 = nmadd(p11, a23, madd(p12, a13, mul(p13, a03)));
    const double t2 = nmadd(f8, a23, madd(f9, a13, mul(f10, a03)));
    const double v[12] = {f13, f12, f11, t0, p13, p12, p11, t1, f10, f9, f8, t2};
    for (int k = 0; k < 12; ++k) out[k] = rt::fp::store_single_ftz(v[k]);
    return true;
}

bool mtx_inverse(rt::Cpu& c) {
    if (c.gqr[0] != 0) return false;
    uint32_t out[12];
    if (!inverse(c.r[3], out)) {
        c.r[3] = 0;
        return true;
    }
    const uint32_t dst = c.r[4];
    for (uint32_t k = 0; k < 12; ++k) rt::poke32(dst + 4 * k, out[k]);
    c.r[3] = 1;
    return true;
}

bool mtx_concat(rt::Cpu& c) {
    if (c.gqr[0] != 0) return false;  // (the library expects GQR0 to load floats as they are: else the lifted code)
    uint32_t out[12];
    concat(c.r[3], c.r[4], out);
    const uint32_t ab = c.r[5];
    for (uint32_t k = 0; k < 12; ++k) rt::poke32(ab + 4 * k, out[k]);
    return true;
}

// QILIN_NATIVE_MATH=check: the native result worked out, the lifted code run
// (its result kept), and the two compared word by word.
std::atomic<uint64_t> g_checked{0}, g_differed{0}, g_inverses{0};  // (all checked calls; of them, inverses)
bool mtx_concat_check(rt::Cpu& c) {
    if (c.gqr[0] != 0) return false;
    const uint32_t a = c.r[3], b = c.r[4], ab = c.r[5];
    uint32_t out[12];
    concat(a, b, out);
    rt::call_original(c, kMtxConcat);
    int differ = -1;
    for (uint32_t k = 0; k < 12 && differ < 0; ++k)
        if (rt::peek32(ab + 4 * k) != out[k]) differ = static_cast<int>(k);
    const uint64_t n = ++g_checked;
    if (differ >= 0) {
        const uint64_t d = ++g_differed;
        if (d <= 10)
            rt::log("native math: the matrix product differs at word %d: lifted %08X, native %08X (a %08X, b %08X, ab %08X)", differ,
                    rt::peek32(ab + 4 * static_cast<uint32_t>(differ)), out[differ], a, b, ab);
    }
    if (n % 100000 == 0)
        rt::log("native math: %llu calls checked (%llu inverses), %llu differed", static_cast<unsigned long long>(n),
                static_cast<unsigned long long>(g_inverses.load()), static_cast<unsigned long long>(g_differed.load()));
    return true;
}
bool mtx_inverse_check(rt::Cpu& c) {
    if (c.gqr[0] != 0) return false;
    const uint32_t src = c.r[3], dst = c.r[4];
    uint32_t out[12];
    const bool ok = inverse(src, out);
    rt::call_original(c, kMtxInverse);
    ++g_inverses;
    int differ = (c.r[3] != 0) != ok ? 12 : -1;  // 12: the answer itself
    for (uint32_t k = 0; ok && k < 12 && differ < 0; ++k)
        if (rt::peek32(dst + 4 * k) != out[k]) differ = static_cast<int>(k);
    const uint64_t n = ++g_checked;
    if (differ >= 0) {
        const uint64_t d = ++g_differed;
        if (d <= 10)
            rt::log("native math: the matrix inverse differs at word %d: lifted %08X, native %08X (m %08X, inv %08X)", differ,
                    differ == 12 ? c.r[3] : rt::peek32(dst + 4 * static_cast<uint32_t>(differ)), differ == 12 ? uint32_t{ok} : out[differ],
                    src, dst);
    }
    if (n % 100000 == 0)
        rt::log("native math: %llu calls checked (%llu inverses), %llu differed", static_cast<unsigned long long>(n),
                static_cast<unsigned long long>(g_inverses.load()), static_cast<unsigned long long>(g_differed.load()));
    return true;
}

}  // namespace

void install_native_math(const char* program_sha256, bool fast_fp) {
    if (!fast_fp || std::strcmp(program_sha256, kBczpV0) != 0) return;
    const char* e = std::getenv("QILIN_NATIVE_MATH");
    if (e && std::strcmp(e, "0") == 0) return;
    const bool check = e && std::strcmp(e, "check") == 0;
    rt::override_function(kMtxConcat, check ? &mtx_concat_check : &mtx_concat);
    rt::override_function(kMtxInverse, check ? &mtx_inverse_check : &mtx_inverse);
    rt::log("native math: the matrix product and inverse (PSMTXConcat, PSMTXInverse)%s", check ? ", checked against the lifted code" : "");
}

}  // namespace windwaker
