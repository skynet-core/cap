// cap-toolchain ed25519: the embedded signature verifier for signed
// toolchain catalogs (T01 contract "ed25519, minisign-style"; M0 owner
// decision: a local dev keypair with its public key embedded in cap).
// Verification only — signing lives in the dev pipeline tooling (openssl).
//
// Correctness basis: the formulas below are a port of a Python reference
// validated 2026-12-09 by (1) group axioms (identity, inverse,
// commutativity, associativity, [l]B = O), (2) all five RFC 8032 Ed25519
// test vectors, and (3) an openssl oracle loop (verify + tamper/cross-key
// negatives). The C++ port is cross-validated by embedded vectors
// (SHA-512 digests, field multiplications, signature verify/reject) in
// tests/ed25519_test.cpp; constants were generated from the validated
// reference, never typed from memory.
//
// shortcut: scalar multiplication is MSB-first double-and-add with two
// field inversions per point operation (~10^5-10^6 field mults per verify,
// tens of milliseconds). Fine for catalog verification (once per fetch);
// upgrade to extended-coordinate unified formulas + a base-point table if
// verification ever lands on a hot path.
module;

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

export module cap.toolchain.ed25519;

export namespace cap::toolchain {

/// SHA-512 message digest (FIPS 180-4), 64 bytes.
/// @param[in] message std::span<const std::byte> — Bytes to hash.
/// @return std::array<std::byte, 64> — The digest.
/// @throws std::bad_alloc If padding allocation fails.
std::array<std::byte, 64> sha512(std::span<const std::byte> message);

/// Verify an ed25519 signature (RFC 8032 section 5.1.7) over a message.
/// @param[in] public_key std::span<const std::byte> — Exactly 32 bytes: the
///        encoded point (little-endian y with bit 255 cleared plus the
///        x-parity sign bit).
/// @param[in] message std::span<const std::byte> — Any bytes.
/// @param[in] signature std::span<const std::byte> — Exactly 64 bytes: the
///        encoded R point followed by the little-endian scalar s.
/// @return bool — true only for a valid signature over the message under
///         the key. Malformed lengths/encodings, off-curve points and
///         non-canonical scalars (s >= L) return false; the function never
///         throws.
/// @throws std::bad_alloc If hashing allocation fails.
bool ed25519_verify(std::span<const std::byte> public_key,
                    std::span<const std::byte> message,
                    std::span<const std::byte> signature);

/// Test support: field multiplication mod p = 2^255 - 19 over four
/// little-endian 64-bit limbs. Exposed solely so tests/ed25519_test.cpp can
/// pin the modular reduction in isolation against generated cross-
/// validation vectors; it is not part of the catalog/bundle/store contract
/// surface and no production caller outside this module exists.
/// @param[in] a_limbs, b_limbs std::span<const std::uint64_t> — Four-limb
///        operands (any 256-bit values; reduced internally).
/// @return std::array<std::uint64_t, 4> — Canonical (a*b mod p) limbs.
std::array<std::uint64_t, 4> ed25519_field_mul_test(
    std::span<const std::uint64_t> a_limbs,
    std::span<const std::uint64_t> b_limbs);

} // namespace cap::toolchain

namespace cap::toolchain {
namespace {

// ---------------------------------------------------------------------------
// Field arithmetic mod p = 2^255 - 19. Elements are four little-endian
// 64-bit limbs in canonical form (< p).
// ---------------------------------------------------------------------------

using F = std::array<std::uint64_t, 4>;

constexpr F k_zero{0, 0, 0, 0};
constexpr F k_one{1, 0, 0, 0};
constexpr F k_p{0xFFFFFFFFFFFFFFEDULL, 0xFFFFFFFFFFFFFFFFULL,
                0xFFFFFFFFFFFFFFFFULL, 0x7FFFFFFFFFFFFFFFULL};
// d = -121665/121666 mod p (validated against the RFC decimal).
constexpr F k_d{0x75EB4DCA135978A3ULL, 0x00700A4D4141D8ABULL,
                0x8CC740797779E898ULL, 0x52036CEE2B6FFE73ULL};
// sqrt(-1) mod p (validated: squares to p-1).
constexpr F k_sqrt_m1{0xC4EE1B274A0EA0B0ULL, 0x2F431806AD2FE478ULL,
                      0x2B4D00993DFBD7A7ULL, 0x2B8324804FC1DF0BULL};
// The base point B = (x, 4/5) — encoding 58 66..66 (validated).
constexpr F k_bx{0xC9562D608F25D51AULL, 0x692CC7609525A7B2ULL,
                 0xC0A4E231FDD6DC5CULL, 0x216936D3CD6E53FEULL};
constexpr F k_by{0x6666666666666658ULL, 0x6666666666666666ULL,
                 0x6666666666666666ULL, 0x6666666666666666ULL};
// L = 2^252 + 27742317777372353535851937790883648493 (RFC 8032).
constexpr F k_l{0x5812631A5CF5D3EDULL, 0x14DEF9DEA2F79CD6ULL, 0,
                0x1000000000000000ULL};
// Exponents: p-2 (inversion) and (p+3)/8 (field square root, p = 5 mod 8).
constexpr F k_p_minus_2{0xFFFFFFFFFFFFFFEBULL, 0xFFFFFFFFFFFFFFFFULL,
                        0xFFFFFFFFFFFFFFFFULL, 0x7FFFFFFFFFFFFFFFULL};
constexpr F k_sqrt_exp{0xFFFFFFFFFFFFFFFEULL, 0xFFFFFFFFFFFFFFFFULL,
                       0xFFFFFFFFFFFFFFFFULL, 0x0FFFFFFFFFFFFFFFULL};

/// Total order of two 4-limb values (little-endian).
/// @param[in] a, b const F& — Values.
/// @return int — <0, 0 or >0 as a <, == or > b.
int f_cmp(const F &a, const F &b) {
  for (int i = 3; i >= 0; --i)
    if (a[i] != b[i])
      return a[i] < b[i] ? -1 : 1;
  return 0;
}

/// a >= b.
/// @param[in] a, b const F& — Values.
/// @return bool — Comparison result.
bool f_ge(const F &a, const F &b) { return f_cmp(a, b) >= 0; }

/// a == b.
/// @param[in] a, b const F& — Values.
/// @return bool — Equality.
bool f_eq(const F &a, const F &b) { return f_cmp(a, b) == 0; }

/// a is zero.
/// @param[in] a const F& — Value.
/// @return bool — True when every limb is zero.
bool f_is_zero(const F &a) { return (a[0] | a[1] | a[2] | a[3]) == 0; }

/// Add a small constant to four limbs; return the carry out.
/// @param[in,out] x F — Accumulator (< 2^256 before the call).
/// @param[in] small std::uint64_t — Constant (< 2^20 at every use here).
/// @return std::uint64_t — Carry out.
std::uint64_t f_add_small(F &x, std::uint64_t small) {
  std::uint64_t carry = small;
  for (int i = 0; i < 4; ++i) {
    const std::uint64_t sum = x[i] + carry;
    const std::uint64_t overflow = sum < carry ? 1 : 0;
    x[i] = sum;
    carry = overflow;
  }
  return carry;
}

/// a + b mod p for canonical inputs (a + b < 2p < 2^256: no limb overflow;
/// one conditional subtraction normalizes).
/// @param[in] a, b const F& — Canonical inputs.
/// @return F — Canonical sum.
F f_add(const F &a, const F &b) {
  F r{};
  std::uint64_t carry = 0;
  for (int i = 0; i < 4; ++i) {
    const __uint128_t v =
        static_cast<__uint128_t>(a[i]) + b[i] + carry;
    r[i] = static_cast<std::uint64_t>(v);
    carry = static_cast<std::uint64_t>(v >> 64);
  }
  if (f_ge(r, k_p)) {
    std::uint64_t borrow = 0;
    for (int i = 0; i < 4; ++i) {
      const std::uint64_t d1 = r[i] - k_p[i];
      const std::uint64_t br1 = r[i] < k_p[i] ? 1 : 0;
      const std::uint64_t d2 = d1 - borrow;
      const std::uint64_t br2 = d1 < borrow ? 1 : 0;
      r[i] = d2;
      borrow = br1 + br2;
    }
  }
  return r;
}

/// a - b mod p for canonical inputs.
/// @param[in] a, b const F& — Canonical inputs.
/// @return F — Canonical difference.
F f_sub(const F &a, const F &b) {
  F r{};
  std::uint64_t borrow = 0;
  for (int i = 0; i < 4; ++i) {
    const std::uint64_t d1 = a[i] - b[i];
    const std::uint64_t br1 = a[i] < b[i] ? 1 : 0;
    const std::uint64_t d2 = d1 - borrow;
    const std::uint64_t br2 = d1 < borrow ? 1 : 0;
    r[i] = d2;
    borrow = br1 + br2;
  }
  if (borrow) {
    // a < b: result = (a + p) - b. a + p < 2p < 2^256 (no overflow). The
    // second subtraction cannot borrow out of the top limb (a + p > b as a
    // whole), but it borrows BETWEEN limbs — the carry chain is required.
    F t{};
    std::uint64_t carry = 0;
    for (int i = 0; i < 4; ++i) {
      const __uint128_t v =
          static_cast<__uint128_t>(a[i]) + k_p[i] + carry;
      t[i] = static_cast<std::uint64_t>(v);
      carry = static_cast<std::uint64_t>(v >> 64);
    }
    std::uint64_t borrow2 = 0;
    for (int i = 0; i < 4; ++i) {
      const std::uint64_t d1 = t[i] - b[i];
      const std::uint64_t br1 = t[i] < b[i] ? 1 : 0;
      const std::uint64_t d2 = d1 - borrow2;
      const std::uint64_t br2 = d1 < borrow2 ? 1 : 0;
      r[i] = d2;
      borrow2 = br1 + br2;
    }
    // borrow2 == 0 guaranteed (a + p > b); no further normalization needed
    // (result < p since a < b).
  }
  return r;
}

/// Multiply two field elements and reduce mod p.
///
/// The 512-bit schoolbook product t is reduced with 2^256 = 38 (mod p):
/// value = L + H*2^256 = L + 38*H; 38*H = hlo + h_hi*2^256 with h_hi < 38,
/// so value = (L + hlo) + 38*(carry + h_hi), the small term folded with
/// weight 38 until no carry remains (bounded: the residual stays tiny),
/// then the bit-255 fold (2^255 = 19) and one conditional subtraction.
/// @param[in] a, b const F& — Canonical inputs.
/// @return F — Canonical product.
F f_mul(const F &a, const F &b) {
  std::uint64_t t[8] = {0, 0, 0, 0, 0, 0, 0, 0};
  for (int i = 0; i < 4; ++i) {
    std::uint64_t carry = 0;
    for (int j = 0; j < 4; ++j) {
      const __uint128_t v = static_cast<__uint128_t>(a[i]) * b[j] +
                               t[i + j] + carry;
      t[i + j] = static_cast<std::uint64_t>(v);
      carry = static_cast<std::uint64_t>(v >> 64);
    }
    int k = i + 4;
    while (carry != 0 && k < 8) {
      const std::uint64_t sum = t[k] + carry;
      const std::uint64_t overflow = sum < carry ? 1 : 0;
      t[k] = sum;
      carry = overflow;
      ++k;
    }
  }
  // H = t[4..7]; 38*H = hlo + h_hi*2^256.
  std::uint64_t hlo[4] = {0, 0, 0, 0};
  std::uint64_t carry = 0;
  for (int i = 0; i < 4; ++i) {
    const __uint128_t v =
        static_cast<__uint128_t>(t[4 + i]) * 38 + carry;
    hlo[i] = static_cast<std::uint64_t>(v);
    carry = static_cast<std::uint64_t>(v >> 64);
  }
  const std::uint64_t h_hi = carry;
  // r = L + hlo.
  F r{};
  carry = 0;
  for (int i = 0; i < 4; ++i) {
    const __uint128_t v =
        static_cast<__uint128_t>(t[i]) + hlo[i] + carry;
    r[i] = static_cast<std::uint64_t>(v);
    carry = static_cast<std::uint64_t>(v >> 64);
  }
  // value = r + 38*(carry + h_hi); small <= 38*(1+37) = 1444.
  std::uint64_t out = f_add_small(r, 38 * (carry + h_hi));
  // Each fold re-adds weight 38; the residual stays tiny, so this terminates
  // in at most two iterations (guarded at four).
  int guard = 0;
  while (out != 0 && guard++ < 4)
    out = f_add_small(r, 38 * out);
  // Bit-255 fold (2^255 = 19 mod p), then one conditional subtraction.
  const std::uint64_t b255 = r[3] >> 63;
  r[3] &= (1ULL << 63) - 1;
  f_add_small(r, 19 * b255);
  if (f_ge(r, k_p)) {
    std::uint64_t borrow = 0;
    for (int i = 0; i < 4; ++i) {
      const std::uint64_t d1 = r[i] - k_p[i];
      const std::uint64_t br1 = r[i] < k_p[i] ? 1 : 0;
      const std::uint64_t d2 = d1 - borrow;
      const std::uint64_t br2 = d1 < borrow ? 1 : 0;
      r[i] = d2;
      borrow = br1 + br2;
    }
  }
  return r;
}

/// Square.
/// @param[in] a const F& — Canonical input.
/// @return F — Canonical square.
F f_sqr(const F &a) { return f_mul(a, a); }

/// Negate (p - a; zero maps to zero).
/// @param[in] a const F& — Canonical input.
/// @return F — Canonical negation.
F f_neg(const F &a) { return f_is_zero(a) ? k_zero : f_sub(k_zero, a); }

/// Exponentiation by square-and-multiply over a fixed 256-bit window.
/// @param[in] base const F& — Canonical base.
/// @param[in] exp const F& — Exponent (< 2^256).
/// @return F — base^exp mod p.
F f_pow(const F &base, const F &exp) {
  F r = k_one;
  for (int bit = 255; bit >= 0; --bit) {
    r = f_sqr(r);
    if ((exp[static_cast<std::size_t>(bit) / 64] >>
         (static_cast<unsigned>(bit) % 64)) &
        1ULL)
      r = f_mul(r, base);
  }
  return r;
}

/// Modular inverse via Fermat (p prime): a^(p-2).
/// @param[in] a const F& — Canonical nonzero input.
/// @return F — a^-1 mod p.
F f_inv(const F &a) { return f_pow(a, k_p_minus_2); }

/// Load four little-endian 64-bit limbs from a 32-byte little-endian buffer.
/// @param[in] b std::span<const std::byte> — Exactly 32 bytes.
/// @return F — The limbs.
F f_from_le32(std::span<const std::byte> b) {
  F r{};
  for (int i = 0; i < 4; ++i) {
    std::uint64_t limb = 0;
    for (int j = 0; j < 8; ++j)
      limb |= static_cast<std::uint64_t>(
                  b[static_cast<std::size_t>(i) * 8 + j])
              << (8 * j);
    r[i] = limb;
  }
  return r;
}

// ---------------------------------------------------------------------------
// SHA-512 (FIPS 180-4). Constants generated from first principles (the
// fractional parts of the roots of the first 80 primes) by the validated
// reference; the test pins them against the SHA-512("abc") vector.
// ---------------------------------------------------------------------------

constexpr std::uint64_t k_sha512_init[8] = {
    0x6A09E667F3BCC908ULL, 0xBB67AE8584CAA73BULL, 0x3C6EF372FE94F82BULL,
    0xA54FF53A5F1D36F1ULL, 0x510E527FADE682D1ULL, 0x9B05688C2B3E6C1FULL,
    0x1F83D9ABFB41BD6BULL, 0x5BE0CD19137E2179ULL};

constexpr std::uint64_t k_sha512_k[80] = {
    0x428A2F98D728AE22ULL, 0x7137449123EF65CDULL, 0xB5C0FBCFEC4D3B2FULL,
    0xE9B5DBA58189DBBCULL, 0x3956C25BF348B538ULL, 0x59F111F1B605D019ULL,
    0x923F82A4AF194F9BULL, 0xAB1C5ED5DA6D8118ULL, 0xD807AA98A3030242ULL,
    0x12835B0145706FBEULL, 0x243185BE4EE4B28CULL, 0x550C7DC3D5FFB4E2ULL,
    0x72BE5D74F27B896FULL, 0x80DEB1FE3B1696B1ULL, 0x9BDC06A725C71235ULL,
    0xC19BF174CF692694ULL, 0xE49B69C19EF14AD2ULL, 0xEFBE4786384F25E3ULL,
    0x0FC19DC68B8CD5B5ULL, 0x240CA1CC77AC9C65ULL, 0x2DE92C6F592B0275ULL,
    0x4A7484AA6EA6E483ULL, 0x5CB0A9DCBD41FBD4ULL, 0x76F988DA831153B5ULL,
    0x983E5152EE66DFABULL, 0xA831C66D2DB43210ULL, 0xB00327C898FB213FULL,
    0xBF597FC7BEEF0EE4ULL, 0xC6E00BF33DA88FC2ULL, 0xD5A79147930AA725ULL,
    0x06CA6351E003826FULL, 0x142929670A0E6E70ULL, 0x27B70A8546D22FFCULL,
    0x2E1B21385C26C926ULL, 0x4D2C6DFC5AC42AEDULL, 0x53380D139D95B3DFULL,
    0x650A73548BAF63DEULL, 0x766A0ABB3C77B2A8ULL, 0x81C2C92E47EDAEE6ULL,
    0x92722C851482353BULL, 0xA2BFE8A14CF10364ULL, 0xA81A664BBC423001ULL,
    0xC24B8B70D0F89791ULL, 0xC76C51A30654BE30ULL, 0xD192E819D6EF5218ULL,
    0xD69906245565A910ULL, 0xF40E35855771202AULL, 0x106AA07032BBD1B8ULL,
    0x19A4C116B8D2D0C8ULL, 0x1E376C085141AB53ULL, 0x2748774CDF8EEB99ULL,
    0x34B0BCB5E19B48A8ULL, 0x391C0CB3C5C95A63ULL, 0x4ED8AA4AE3418ACBULL,
    0x5B9CCA4F7763E373ULL, 0x682E6FF3D6B2B8A3ULL, 0x748F82EE5DEFB2FCULL,
    0x78A5636F43172F60ULL, 0x84C87814A1F0AB72ULL, 0x8CC702081A6439ECULL,
    0x90BEFFFA23631E28ULL, 0xA4506CEBDE82BDE9ULL, 0xBEF9A3F7B2C67915ULL,
    0xC67178F2E372532BULL, 0xCA273ECEEA26619CULL, 0xD186B8C721C0C207ULL,
    0xEADA7DD6CDE0EB1EULL, 0xF57D4F7FEE6ED178ULL, 0x06F067AA72176FBAULL,
    0x0A637DC5A2C898A6ULL, 0x113F9804BEF90DAEULL, 0x1B710B35131C471BULL,
    0x28DB77F523047D84ULL, 0x32CAAB7B40C72493ULL, 0x3C9EBE0A15C9BEBCULL,
    0x431D67C49C100D4CULL, 0x4CC5D4BECB3E42B6ULL, 0x597F299CFC657E2AULL,
    0x5FCB6FAB3AD6FAECULL, 0x6C44198C4A475817ULL};

/// Right rotate.
/// @param[in] x std::uint64_t — Value.
/// @param[in] n unsigned — Rotation count (0 < n < 64).
/// @return std::uint64_t — Rotated value.
std::uint64_t ror64(std::uint64_t x, unsigned n) {
  return (x >> n) | (x << (64 - n));
}

/// Compute the SHA-512 digest.
/// @param[in] message std::span<const std::byte> — Bytes to hash.
/// @return std::array<std::byte, 64> — The digest.
/// @throws std::bad_alloc If the padded buffer cannot be allocated.
std::array<std::byte, 64> sha512_impl(std::span<const std::byte> message) {
  std::size_t padded = message.size() + 1 + 16;
  padded += (128 - (padded % 128)) % 128;
  std::vector<std::byte> buf(padded, std::byte{0});
  for (std::size_t i = 0; i < message.size(); ++i)
    buf[i] = message[i];
  buf[message.size()] = std::byte{0x80};
  // 128-bit big-endian bit length at the end (messages < 2^61 bytes: the
  // high word stays zero).
  const std::uint64_t bits = static_cast<std::uint64_t>(message.size()) * 8ULL;
  for (int i = 0; i < 8; ++i)
    buf[padded - 1 - i] =
        static_cast<std::byte>((bits >> (8 * i)) & 0xFFULL);

  std::uint64_t h[8];
  for (int i = 0; i < 8; ++i)
    h[i] = k_sha512_init[i];
  for (std::size_t off = 0; off < padded; off += 128) {
    std::uint64_t w[80];
    for (int i = 0; i < 16; ++i) {
      std::uint64_t v = 0;
      for (int j = 0; j < 8; ++j)
        v = (v << 8) | static_cast<std::uint64_t>(buf[off + i * 8 + j]);
      w[i] = v;
    }
    for (int i = 16; i < 80; ++i) {
      const std::uint64_t s0 =
          ror64(w[i - 15], 1) ^ ror64(w[i - 15], 8) ^ (w[i - 15] >> 7);
      const std::uint64_t s1 =
          ror64(w[i - 2], 19) ^ ror64(w[i - 2], 61) ^ (w[i - 2] >> 6);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    std::uint64_t a = h[0], b = h[1], c = h[2], d = h[3];
    std::uint64_t e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 80; ++i) {
      const std::uint64_t S1 = ror64(e, 14) ^ ror64(e, 18) ^ ror64(e, 41);
      const std::uint64_t ch = (e & f) ^ ((~e) & g);
      const std::uint64_t T1 = hh + S1 + ch + k_sha512_k[i] + w[i];
      const std::uint64_t S0 = ror64(a, 28) ^ ror64(a, 34) ^ ror64(a, 39);
      const std::uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
      const std::uint64_t T2 = S0 + maj;
      hh = g;
      g = f;
      f = e;
      e = d + T1;
      d = c;
      c = b;
      b = a;
      a = T1 + T2;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += hh;
  }
  std::array<std::byte, 64> out{};
  for (int i = 0; i < 8; ++i)
    for (int j = 0; j < 8; ++j)
      out[static_cast<std::size_t>(i) * 8 + j] =
          static_cast<std::byte>((h[i] >> (8 * (7 - j))) & 0xFFULL);
  return out;
}

// ---------------------------------------------------------------------------
// Group operations on the twisted Edwards curve -x^2 + y^2 = 1 + d*x^2*y^2.
// Affine coordinates; the identity is (0, 1) — the affine addition law
// handles identity, doubling and opposites without special cases, and is
// complete for these parameters (degenerate denominators would require
// x^4 = -1/d, and -1/d is a quadratic non-residue mod p — validated).
// ---------------------------------------------------------------------------

/// Affine curve point.
struct Point {
  F x, y;
};

/// The identity element (0, 1).
/// @return Point — Identity.
Point identity_point() { return Point{k_zero, k_one}; }

/// Curve membership check.
/// @param[in] p const Point& — Point.
/// @return bool — True when -x^2+y^2 = 1+d*x^2*y^2 (mod p).
bool on_curve(const Point &p) {
  const F x2 = f_sqr(p.x);
  const F y2 = f_sqr(p.y);
  const F lhs = f_sub(y2, x2);
  const F rhs = f_add(k_one, f_mul(k_d, f_mul(x2, y2)));
  return f_eq(lhs, rhs);
}

/// Group addition (the validated twisted Edwards law, a = -1):
/// t = d*x1*x2*y1*y2; x3 = (x1*y2+y1*x2)/(1+t); y3 = (y1*y2+x1*x2)/(1-t).
/// @param[in] p, q const Point& — Points.
/// @return Point — p + q (identity when the sum is (0,1)).
Point point_add(const Point &p, const Point &q) {
  const F t = f_mul(k_d, f_mul(f_mul(p.x, q.x), f_mul(p.y, q.y)));
  const F den1 = f_add(k_one, t);
  const F den2 = f_sub(k_one, t);
  if (f_is_zero(den1) || f_is_zero(den2))
    return identity_point(); // unreachable for ed25519; fail closed
  const F x3 = f_mul(f_add(f_mul(p.x, q.y), f_mul(p.y, q.x)), f_inv(den1));
  const F y3 = f_mul(f_add(f_mul(p.y, q.y), f_mul(p.x, q.x)), f_inv(den2));
  return Point{x3, y3};
}

/// Scalar multiplication, MSB-first double-and-add.
/// @param[in] p const Point& — Base point.
/// @param[in] s const F& — Scalar (< 2^256).
/// @return Point — [s]p.
Point point_mul(const Point &p, const F &s) {
  Point r = identity_point();
  for (int bit = 255; bit >= 0; --bit) {
    r = point_add(r, r);
    if ((s[static_cast<std::size_t>(bit) / 64] >>
         (static_cast<unsigned>(bit) % 64)) &
        1ULL)
      r = point_add(r, p);
  }
  return r;
}

/// Decode a 32-byte point encoding (RFC 8032 5.1.3): little-endian y with
/// bit 255 cleared plus the x-parity sign bit; x recovered by the p = 5 mod 8
/// square-root algorithm; off-curve and non-canonical inputs are rejected.
/// @param[in] enc std::span<const std::byte> — Exactly 32 bytes.
/// @param[out] out Point — Filled on success.
/// @return bool — True when the encoding decodes to an on-curve point.
bool decode_point(std::span<const std::byte> enc, Point &out) {
  if (enc.size() != 32)
    return false;
  const std::uint64_t sign =
      (static_cast<std::uint64_t>(enc[31]) >> 7) & 1;
  std::array<std::byte, 32> yb{};
  for (int i = 0; i < 32; ++i)
    yb[i] = enc[i];
  yb[31] = static_cast<std::byte>(static_cast<unsigned>(yb[31]) & 0x7Fu);
  const F y = f_from_le32(yb);
  if (f_ge(y, k_p))
    return false;
  const F y2 = f_sqr(y);
  // x^2 = (y^2 - 1) / (d*y^2 + 1)
  const F num = f_sub(y2, k_one);
  const F den = f_add(f_mul(k_d, y2), k_one);
  if (f_is_zero(den))
    return false;
  const F x2 = f_mul(num, f_inv(den));
  if (f_is_zero(x2)) {
    if (sign)
      return false; // x = 0 with the sign bit set: non-canonical
    const Point cand{x2, y};
    if (!on_curve(cand))
      return false;
    out = cand;
    return true;
  }
  const F r = f_pow(x2, k_sqrt_exp);
  F x{};
  if (f_eq(f_sqr(r), x2)) {
    x = r;
  } else if (f_eq(f_sqr(r), f_neg(x2))) {
    x = f_mul(r, k_sqrt_m1);
  } else {
    return false; // not a square
  }
  if ((x[0] & 1) != sign)
    x = f_neg(x);
  const Point cand{x, y};
  if (!on_curve(cand))
    return false;
  out = cand;
  return true;
}

/// Reduce a 512-bit value (eight little-endian limbs) modulo L by binary
/// long division — one pass, obviously correct, once per verification.
/// @param[in] h const std::uint64_t[8] — Little-endian limbs.
/// @return F — The residue (< L).
F reduce_mod_l(const std::uint64_t h[8]) {
  F r = k_zero;
  for (int bit = 511; bit >= 0; --bit) {
    const std::uint64_t input_bit =
        (h[static_cast<std::size_t>(bit) / 64] >>
         (static_cast<unsigned>(bit) % 64)) &
        1ULL;
    // r = 2r + input_bit (r < L < 2^253 keeps this inside four limbs).
    std::uint64_t carry = input_bit;
    for (int i = 0; i < 4; ++i) {
      const __uint128_t v = static_cast<__uint128_t>(r[i]) * 2 + carry;
      r[i] = static_cast<std::uint64_t>(v);
      carry = static_cast<std::uint64_t>(v >> 64);
    }
    if (f_ge(r, k_l)) {
      std::uint64_t borrow = 0;
      for (int i = 0; i < 4; ++i) {
        const std::uint64_t d1 = r[i] - k_l[i];
        const std::uint64_t br1 = r[i] < k_l[i] ? 1 : 0;
        const std::uint64_t d2 = d1 - borrow;
        const std::uint64_t br2 = d1 < borrow ? 1 : 0;
        r[i] = d2;
        borrow = br1 + br2;
      }
    }
  }
  return r;
}

} // namespace

std::array<std::byte, 64> sha512(std::span<const std::byte> message) {
  return sha512_impl(message);
}

std::array<std::uint64_t, 4> ed25519_field_mul_test(
    std::span<const std::uint64_t> a_limbs,
    std::span<const std::uint64_t> b_limbs) {
  F a{}, b{};
  for (int i = 0; i < 4; ++i) {
    a[i] = a_limbs[i];
    b[i] = b_limbs[i];
  }
  return f_mul(a, b);
}

bool ed25519_verify(std::span<const std::byte> public_key,
                    std::span<const std::byte> message,
                    std::span<const std::byte> signature) {
  if (public_key.size() != 32 || signature.size() != 64)
    return false;
  Point a_key{};
  Point r_point{};
  if (!decode_point(public_key, a_key))
    return false;
  if (!decode_point(signature.subspan(0, 32), r_point))
    return false;
  // Canonical scalar: s < L (rejects the malleable high range).
  const F s = f_from_le32(signature.subspan(32, 32));
  if (f_ge(s, k_l))
    return false;
  // k = SHA512(R || A || M) mod L over the ORIGINAL encoded bytes.
  std::vector<std::byte> hinput;
  hinput.reserve(64 + message.size());
  hinput.insert(hinput.end(), signature.begin(), signature.begin() + 32);
  hinput.insert(hinput.end(), public_key.begin(), public_key.end());
  hinput.insert(hinput.end(), message.begin(), message.end());
  const auto digest = sha512_impl(hinput);
  std::uint64_t hlimbs[8];
  for (int i = 0; i < 8; ++i) {
    std::uint64_t limb = 0;
    for (int j = 0; j < 8; ++j)
      limb |= static_cast<std::uint64_t>(
                  digest[static_cast<std::size_t>(i) * 8 + j])
              << (8 * j);
    hlimbs[i] = limb;
  }
  const F k = reduce_mod_l(hlimbs);
  // RFC 8032 5.1.7: valid iff [s]B == R + [k]A.
  const Point lhs = point_mul(Point{k_bx, k_by}, s);
  const Point rhs = point_add(r_point, point_mul(a_key, k));
  return f_eq(lhs.x, rhs.x) && f_eq(lhs.y, rhs.y);
}

} // namespace cap::toolchain
