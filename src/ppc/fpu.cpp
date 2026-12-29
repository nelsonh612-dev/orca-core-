// Orca Core — PowerPC floating-point engine. See fpu.hpp for the design.
// This file must be compiled with -frounding-math (set in CMakeLists.txt) so
// the compiler does not fold or reorder arithmetic across rounding-mode changes.
#include <limits>
#include <bit>
#include "orca/ppc/fpu.hpp"

#include <algorithm>
#include <cfenv>
#include <cmath>
#include <cstring>

#if defined(__clang__)
#pragma STDC FENV_ACCESS ON
#endif

namespace orca::ppc::fpu {

double to_double(u64 b) noexcept { double d; std::memcpy(&d, &b, sizeof d); return d; }
u64 from_double(double d) noexcept { u64 b; std::memcpy(&b, &d, sizeof b); return b; }

namespace {

int host_mode(unsigned rn) noexcept {
    switch (rn & 3U) {
    case 0: return FE_TONEAREST;
    case 1: return FE_TOWARDZERO;
    case 2: return FE_UPWARD;
    default: return FE_DOWNWARD;
    }
}

// Restores the host default rounding mode on every exit path.
struct RoundingGuard {
    RoundingGuard() = default;
    RoundingGuard(const RoundingGuard&) = delete;
    RoundingGuard& operator=(const RoundingGuard&) = delete;
    ~RoundingGuard() { std::fesetround(FE_TONEAREST); }
};

// Operands go through volatile objects so the computation is performed
// exactly where it appears, after the preceding fesetround()/feclearexcept().
double compute(Op op, double a, double b, double c) {
    volatile double va = a, vb = b, vc = c;
    switch (op) {
    case Op::Add: return va + vb;
    case Op::Sub: return va - vb;
    case Op::Mul: return va * vc;
    case Op::Div: return va / vb;
    case Op::MAdd: case Op::NMAdd: return std::fma(va, vc, vb);
    case Op::MSub: case Op::NMSub: return std::fma(va, vc, -vb);
    case Op::Round: return vb;
    default: return 0.0;
    }
}

constexpr u64 quiet(u64 b) noexcept { return b | kQuietBit; }
constexpr u64 truncate_to_single_format(u64 b) noexcept { return b & 0xFFFFFFFFE0000000ULL; }

Result special(u64 bits, u32 exceptions, bool single) {
    Result r;
    r.bits = bits;
    r.exceptions = exceptions;
    r.fprf = classify(bits, single);
    return r;
}

// The hardware estimate tables (Dolphin, Source/Core/Common/FloatUtils.cpp, GPL-2.0-or-later).
struct BaseAndDec { s32 base, dec; };
constexpr BaseAndDec kRsqrteTable[32] = {
    {0x1a7e800, -0x568}, {0x17cb800, -0x4f3}, {0x1552800, -0x48d}, {0x130c000, -0x435},
    {0x10f2000, -0x3e7}, {0x0eff000, -0x3a2}, {0x0d2e000, -0x365}, {0x0b7c000, -0x32e},
    {0x09e5000, -0x2fc}, {0x0867000, -0x2d0}, {0x06ff000, -0x2a8}, {0x05ab800, -0x283},
    {0x046a000, -0x261}, {0x0339800, -0x243}, {0x0218800, -0x226}, {0x0105800, -0x20b},
    {0x3ffa000, -0x7a4}, {0x3c29000, -0x700}, {0x38aa000, -0x670}, {0x3572000, -0x5f2},
    {0x3279000, -0x584}, {0x2fb7000, -0x524}, {0x2d26000, -0x4cc}, {0x2ac0000, -0x47e},
    {0x2881000, -0x43a}, {0x2665000, -0x3fa}, {0x2468000, -0x3c2}, {0x2287000, -0x38e},
    {0x20c1000, -0x35e}, {0x1f12000, -0x332}, {0x1d79000, -0x30a}, {0x1bf4000, -0x2e6},
};
constexpr BaseAndDec kFresTable[32] = {
    {0x7ff800, 0x3e1}, {0x783800, 0x3a7}, {0x70ea00, 0x371}, {0x6a0800, 0x340}, {0x638800, 0x313},
    {0x5d6200, 0x2ea}, {0x579000, 0x2c4}, {0x520800, 0x2a0}, {0x4cc800, 0x27f}, {0x47ca00, 0x261},
    {0x430800, 0x245}, {0x3e8000, 0x22a}, {0x3a2c00, 0x212}, {0x360800, 0x1fb}, {0x321400, 0x1e5},
    {0x2e4a00, 0x1d1}, {0x2aa800, 0x1be}, {0x272c00, 0x1ac}, {0x23d600, 0x19b}, {0x209e00, 0x18b},
    {0x1d8800, 0x17c}, {0x1a9000, 0x16e}, {0x17ae00, 0x15b}, {0x14f800, 0x15b}, {0x124400, 0x143},
    {0x0fbe00, 0x143}, {0x0d3800, 0x12d}, {0x0ade00, 0x12d}, {0x088400, 0x11a}, {0x065000, 0x11a},
    {0x041c00, 0x108}, {0x020c00, 0x106},
};

// finite, positive, nonzero (the callers handle the rest)
double rsqrt_estimate(double val) {
    s64 integral = static_cast<s64>(std::bit_cast<u64>(val));
    s64 mantissa = integral & ((1LL << 52) - 1);
    const s64 sign = integral & static_cast<s64>(1ULL << 63);
    s64 exponent = integral & (0x7FFLL << 52);
    if (exponent == 0) { // normalise a denormal
        do {
            exponent -= 1LL << 52;
            mantissa <<= 1;
        } while ((mantissa & (1LL << 52)) == 0);
        mantissa &= (1LL << 52) - 1;
        exponent += 1LL << 52;
    }
    const s64 exponent_lsb = exponent & (1LL << 52);
    exponent = ((0x3FFLL << 52) - ((exponent - (0x3FELL << 52)) / 2)) & (0x7FFLL << 52);
    integral = sign | exponent;
    const int i = static_cast<int>((exponent_lsb | mantissa) >> 37);
    const BaseAndDec& e = kRsqrteTable[i / 2048];
    integral |= static_cast<s64>(e.base + e.dec * (i % 2048)) << 26;
    return std::bit_cast<double>(static_cast<u64>(integral));
}

// finite, nonzero (zero, infinity and NaN are handled by the caller)
double reciprocal_estimate(double val) {
    s64 integral = static_cast<s64>(std::bit_cast<u64>(val));
    const s64 mantissa = integral & ((1LL << 52) - 1);
    const s64 sign = integral & static_cast<s64>(1ULL << 63);
    s64 exponent = integral & (0x7FFLL << 52);
    if (exponent < (895LL << 52)) return std::copysign(static_cast<double>(std::numeric_limits<float>::max()), val);
    if (exponent >= (1149LL << 52)) return std::copysign(0.0, val);
    exponent = (0x7FDLL << 52) - exponent;
    const int i = static_cast<int>(mantissa >> 37);
    const BaseAndDec& e = kFresTable[i / 1024];
    integral = sign | exponent;
    integral |= static_cast<s64>(e.base - (e.dec * (i % 1024) + 1) / 2) << 29;
    return std::bit_cast<double>(static_cast<u64>(integral));
}

} // namespace

u32 classify(u64 bits, bool single) noexcept {
    if (is_nan(bits)) return CLASS_QNAN;
    const bool neg = sign_of(bits);
    if (is_inf(bits)) return neg ? CLASS_NEG_INF : CLASS_POS_INF;
    if (is_zero(bits)) return neg ? CLASS_NEG_ZERO : CLASS_POS_ZERO;
    const bool denormal = single ? std::fabs(to_double(bits)) < 0x1p-126 : (bits & kExpMask) == 0U;
    if (denormal) return neg ? CLASS_NEG_DENORM : CLASS_POS_DENORM;
    return neg ? CLASS_NEG_NORM : CLASS_POS_NORM;
}

Result flush_non_ieee(const Result& r, bool single) {
    if (!r.tiny || is_nan(r.bits) || is_inf(r.bits)) return r;
    Result f = r;
    f.bits = r.bits & kSignBit;
    f.exceptions |= UX | XX;
    f.fi = true;
    f.fr = false;
    f.fprf = classify(f.bits, single);
    return f;
}

Result arith(Op op, u64 a, u64 b, u64 c, bool single, unsigned rn) {
    // Operands in NaN-propagation priority order (PEM 3.3.6.x: frA, frB, frC).
    u64 operands[3] = {0, 0, 0};
    unsigned count = 0;
    switch (op) {
    case Op::Add: case Op::Sub: case Op::Div: operands[0] = a; operands[1] = b; count = 2; break;
    case Op::Mul: operands[0] = a; operands[1] = c; count = 2; break;
    case Op::MAdd: case Op::MSub: case Op::NMAdd: case Op::NMSub:
        operands[0] = a; operands[1] = b; operands[2] = c; count = 3; break;
    case Op::Round: case Op::ReciprocalEstimate: case Op::RsqrtEstimate:
        operands[0] = b; count = 1; break;
    }
    bool any_snan = false;
    for (unsigned i = 0; i < count; ++i) any_snan = any_snan || is_snan(operands[i]);
    for (unsigned i = 0; i < count; ++i) {
        if (is_nan(operands[i])) {
            u64 n = quiet(operands[i]);
            if (single) n = truncate_to_single_format(n);
            return special(n, any_snan ? VXSNAN : 0U, single);
        }
    }

    // Invalid operations (result: default QNaN)
    const bool ai = is_inf(a), bi = is_inf(b), ci = is_inf(c);
    const bool az = is_zero(a), bz = is_zero(b), cz = is_zero(c);
    u32 invalid = 0;
    switch (op) {
    case Op::Add: if (ai && bi && sign_of(a) != sign_of(b)) invalid = VXISI; break;
    case Op::Sub: if (ai && bi && sign_of(a) == sign_of(b)) invalid = VXISI; break;
    case Op::Mul: if ((ai && cz) || (az && ci)) invalid = VXIMZ; break;
    case Op::Div:
        if (ai && bi) invalid = VXIDI;
        else if (az && bz) invalid = VXZDZ;
        break;
    case Op::MAdd: case Op::MSub: case Op::NMAdd: case Op::NMSub: {
        if ((ai && cz) || (az && ci)) { invalid = VXIMZ; break; }
        if ((ai || ci) && bi) {
            const bool product_negative = sign_of(a) != sign_of(c);
            const bool subtract = op == Op::MSub || op == Op::NMSub;
            const bool addend_negative = sign_of(b) != subtract;
            if (product_negative != addend_negative) invalid = VXISI;
        }
        break;
    }
    case Op::RsqrtEstimate: if (sign_of(b) && !bz) invalid = VXSQRT; break;
    default: break;
    }
    if (invalid != 0U) return special(kDefaultQNaN, invalid, single);

    // Divide by zero
    if (op == Op::Div && bz && !ai) return special(kExpMask | ((a ^ b) & kSignBit), ZX, single);
    if ((op == Op::ReciprocalEstimate || op == Op::RsqrtEstimate) && bz)
        return special(kExpMask | (b & kSignBit), ZX, single);

    if (op == Op::RsqrtEstimate) {
        // Gekko's estimate table (as Dolphin's Common::ApproximateReciprocalSquareRoot,
        // checked by Dolphin's hardware test cputest/reciprocal); ps_rsqrte rounds it to single.
        if (bi) return special(0, 0, single);
        double est = rsqrt_estimate(to_double(b));
        if (single) est = static_cast<double>(static_cast<float>(est));
        return special(from_double(est), 0, single);
    }
    if (op == Op::ReciprocalEstimate) {
        // Gekko's estimate table (Dolphin's Common::ApproximateReciprocal): a single value,
        // no overflow or underflow (tiny inputs give the largest float, huge ones 0).
        return special(from_double(reciprocal_estimate(to_double(b))), 0, true);
    }

    const double fa = to_double(a), fb = to_double(b), fc = to_double(c);
    RoundingGuard guard;

    // 1) Exact result truncated toward zero to 53 bits, plus "was it exact?".
    std::fesetround(FE_TOWARDZERO);
    std::feclearexcept(FE_ALL_EXCEPT);
    volatile double rtz = compute(op, fa, fb, fc);
    const bool inexact_tz = std::fetestexcept(FE_INEXACT) != 0;

    double result = 0.0, truncated = 0.0;
    bool overflow = false, inexact = false;
    if (!single) {
        // 2a) Correctly rounded double in the requested mode.
        std::fesetround(host_mode(rn));
        std::feclearexcept(FE_ALL_EXCEPT);
        volatile double rr = compute(op, fa, fb, fc);
        overflow = std::fetestexcept(FE_OVERFLOW) != 0;
        inexact = std::fetestexcept(FE_INEXACT) != 0;
        result = rr;
        truncated = rtz;
    } else {
        // 2b) Round-to-odd in double, then one rounding to single: no double rounding.
        u64 odd = from_double(rtz);
        if (inexact_tz && !is_inf(odd)) odd |= 1U;
        std::fesetround(host_mode(rn));
        std::feclearexcept(FE_ALL_EXCEPT);
        volatile double odd_value = to_double(odd);
        volatile float rounded = static_cast<float>(odd_value);
        overflow = std::fetestexcept(FE_OVERFLOW) != 0;
        inexact = inexact_tz || std::fetestexcept(FE_INEXACT) != 0;
        result = static_cast<double>(rounded); // exact widening
        std::fesetround(FE_TOWARDZERO);
        volatile double rtz_copy = rtz;
        volatile float rounded_tz = static_cast<float>(rtz_copy);
        truncated = static_cast<double>(rounded_tz);
    }
    std::fesetround(FE_TONEAREST);

    if (op == Op::NMAdd || op == Op::NMSub) { result = -result; truncated = -truncated; }

    const double min_normal = single ? 0x1p-126 : 0x1p-1022;
    const double rtz_value = rtz;
    const bool exact_nonzero = rtz_value != 0.0 || inexact_tz;
    const bool tiny = exact_nonzero && std::fabs(rtz_value) < min_normal; // tininess before rounding

    Result r;
    r.bits = from_double(result);
    r.fi = inexact;
    r.fr = inexact && std::fabs(result) != std::fabs(truncated);
    if (overflow) r.exceptions |= OX;
    if (tiny && inexact) r.exceptions |= UX;
    r.tiny = tiny;
    if (inexact) r.exceptions |= XX;
    r.fprf = classify(r.bits, single);
    return r;
}

namespace {

// x = m * 2^e with |m| in [0.5, 1) (x finite, non-zero).
int exponent_of(double x) noexcept { int e = 0; (void)std::frexp(x, &e); return e; }

} // namespace

// Exponent-adjusted results. The exact result R is rewritten as R' * 2^N with
// operands rescaled by exact powers of two so R' is close to 1: the existing
// engine then rounds R' correctly (same significand and rounding as R, since
// both are normal), and the adjusted result is R' * 2^(N + k), an exact
// scaling. Operands that can only affect the sticky bit are replaced by a
// same-signed value that is also below the rounding position, so the scaled
// operands never leave the normal range.
Result arith_enabled(Op op, u64 a, u64 b, u64 c, bool single, unsigned rn, bool oe, bool ue,
                     bool& adjusted, bool& unrepresentable) {
    adjusted = false;
    unrepresentable = false;
    const Result plain = arith(op, a, b, c, single, rn);
    const bool over = oe && (plain.exceptions & OX) != 0U;
    const bool under = !over && ue && plain.tiny;
    if (!over && !under) return plain;

    const int k = (over ? -1 : 1) * (single ? 192 : 1536);
    Op eff = op;
    double fa = to_double(a), fb = to_double(b), fc = to_double(c);
    if (op == Op::ReciprocalEstimate) { eff = Op::Div; fa = 1.0; } // estimate is 1/B rounded to single

    double xa = 0.0, xb = 0.0, xc = 0.0;
    int n = 0;
    switch (eff) {
    case Op::Mul: {
        int ea = 0, ec = 0;
        xa = std::frexp(fa, &ea); xc = std::frexp(fc, &ec);
        n = ea + ec;
        break;
    }
    case Op::Div: {
        int ea = 0, eb = 0;
        xa = std::frexp(fa, &ea); xb = std::frexp(fb, &eb);
        n = ea - eb;
        break;
    }
    case Op::Add: case Op::Sub: case Op::Round: {
        double pa = eff == Op::Round ? 0.0 : fa, pb = fb;
        int e = -100000;
        if (pa != 0.0) e = std::max(e, exponent_of(pa));
        if (pb != 0.0) e = std::max(e, exponent_of(pb));
        // An operand more than 70 binades below the larger one only sets the
        // sticky bit (the result keeps at least 53 bits above it).
        // (The substitute is built already scaled: +-2^-71 relative to 2^e.)
        auto scaled = [e](double v) {
            if (v != 0.0 && exponent_of(v) < e - 70) return std::copysign(0x1p-71, v);
            return std::ldexp(v, -e);
        };
        xa = scaled(pa); xb = scaled(pb);
        n = e;
        break;
    }
    case Op::MAdd: case Op::MSub: case Op::NMAdd: case Op::NMSub: {
        int ea = 0, ec = 0;
        double ma = std::frexp(fa, &ea), mc = std::frexp(fc, &ec);
        const bool product_zero = fa == 0.0 || fc == 0.0;
        int ep = ea + ec;
        double pb = fb;
        int e = -100000;
        if (!product_zero) e = std::max(e, ep);
        if (pb != 0.0) e = std::max(e, exponent_of(pb));
        // The product has at most 106 significant bits: an addend 120 binades
        // below it is sticky-only, and a product 70 binades below the addend too.
        // Substitutes are built already scaled by 2^-e.
        if (product_zero) { xa = std::copysign(0.0, fa); xc = std::copysign(1.0, fc); }
        else if (pb != 0.0 && ep < exponent_of(pb) - 70) { xa = std::copysign(0.5, ma * mc); xc = 0x1p-70; } // +-2^-71
        else { xa = ma; xc = std::ldexp(mc, ep - e); }
        if (pb != 0.0 && !product_zero && exponent_of(pb) < ep - 120) xb = std::copysign(0x1p-121, pb);
        else xb = std::ldexp(pb, -e);
        n = e;
        break;
    }
    default:
        unrepresentable = true; // estimates other than fres never overflow or underflow
        return plain;
    }

    const Result p = arith(eff, from_double(xa), from_double(xb), from_double(xc), single, rn);
    if ((p.exceptions & (OX | UX)) != 0U || p.tiny || is_nan(p.bits) || is_inf(p.bits) || is_zero(p.bits)) {
        unrepresentable = true;
        return plain;
    }
    double value = to_double(p.bits);
    if (op == Op::NMAdd || op == Op::NMSub) { /* sign already applied by arith(eff = op) */ }
    const double scaled = std::ldexp(value, n + k);
    const double fmag = std::fabs(scaled);
    const bool fits = single ? (fmag >= 0x1p-126 && fmag <= 0x1.fffffep127) : (fmag >= 0x1p-1022 && !std::isinf(scaled));
    if (!fits) { unrepresentable = true; return plain; }

    Result r;
    r.bits = from_double(scaled);
    r.fr = p.fr;
    r.fi = p.fi;
    r.exceptions = (over ? OX : UX) | (p.fi ? XX : 0U);
    r.tiny = under;
    r.fprf = classify(r.bits, single);
    adjusted = true;
    return r;
}

u64 load_single(u32 word) noexcept {
    const u64 sign = static_cast<u64>(word >> 31) << 63;
    const u32 exp = (word >> 23) & 0xFFU;
    u32 frac = word & 0x7FFFFFU;
    if (exp == 0xFFU) return sign | kExpMask | (static_cast<u64>(frac) << 29); // Inf/NaN, SNaN preserved
    if (exp != 0U) return sign | (static_cast<u64>(exp - 127U + 1023U) << 52) | (static_cast<u64>(frac) << 29);
    if (frac == 0U) return sign;
    int e = -126; // denormal: normalise
    while ((frac & 0x800000U) == 0U) { frac <<= 1U; --e; }
    frac &= 0x7FFFFFU;
    return sign | (static_cast<u64>(e + 1023) << 52) | (static_cast<u64>(frac) << 29);
}

u32 store_single(u64 bits) noexcept {
    const u32 dexp = static_cast<u32>((bits >> 52) & 0x7FFU);
    if (dexp > 896U || (bits & ~kSignBit) == 0U) {
        // WORD[0:1] = frS[0:1], WORD[2:31] = frS[5:34] (no rounding)
        return static_cast<u32>(((bits >> 32) & 0xC0000000U) | ((bits >> 29) & 0x3FFFFFFFU));
    }
    if (dexp >= 874U) { // denormalise into the single format
        int exp = static_cast<int>(dexp) - 1023;
        u64 frac = (1ULL << 52) | (bits & kFracMask);
        while (exp < -126) { frac >>= 1U; ++exp; }
        return static_cast<u32>(((bits >> 63) << 31) | ((frac >> 29) & 0x7FFFFFU));
    }
    // PEM: result undefined for magnitudes below the single denormal range;
    // a signed zero is stored (documented choice, see README).
    return static_cast<u32>((bits >> 63) << 31);
}

IntResult to_int32(u64 b, unsigned rn, bool round_toward_zero) {
    IntResult r;
    if (is_nan(b)) {
        r.value = 0x80000000U;
        r.exceptions = VXCVI | (is_snan(b) ? VXSNAN : 0U);
        return r;
    }
    const double d = to_double(b);
    double rounded;
    {
        RoundingGuard guard;
        std::fesetround(round_toward_zero ? FE_TOWARDZERO : host_mode(rn));
        volatile double v = d;
        volatile double ri = std::nearbyint(v);
        rounded = ri;
    }
    if (rounded > 2147483647.0) { r.value = 0x7FFFFFFFU; r.exceptions = VXCVI; return r; }
    if (rounded < -2147483648.0) { r.value = 0x80000000U; r.exceptions = VXCVI; return r; }
    r.value = static_cast<u32>(static_cast<s32>(rounded));
    r.fi = rounded != d;
    r.fr = std::fabs(rounded) > std::fabs(d);
    if (r.fi) r.exceptions = XX;
    return r;
}

u32 compare(u64 a, u64 b) noexcept {
    if (is_nan(a) || is_nan(b)) return 1U;
    const double x = to_double(a), y = to_double(b);
    return x < y ? 8U : (x > y ? 4U : 2U);
}

} // namespace orca::ppc::fpu
