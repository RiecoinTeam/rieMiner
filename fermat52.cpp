// (c) 2026 rieMiner contributors
// Batched base 2 Fermat Test using AVX-512 IFMA with 52 bit limbs and delayed carries.
//
// Eight numbers are tested at once, one per 64 bit lane of the 512 bit registers. Each number is split in limbs of 52 bits. The IFMA instructions
// (vpmadd52luq, vpmadd52huq) add the lower or the upper 52 bits of the 104 bit product of two limbs to a 64 bit lane, so thousands of such
// partial products can be accumulated in a column before any carry has to be propagated. Compared to 28 or 32 bit limbs, there are about
// half as many limbs, so a quarter of the limb products.
//
// The modular squarings use the Montgomery Reduction with R = 2^(52n), n being the number of limbs. n is chosen such that R >= 16M for a
// modulus M, so that values can be kept below 4M without ever needing a comparison or a conditional subtraction:
//   * the Montgomery Squaring of x < 4M gives (x^2 + qM)/R < 16M^2/R + M <= 2M;
//   * as the base is 2, the multiplication of the square and multiply algorithm is a doubling, which gives a value < 4M.
// At the end, a Montgomery Reduction of the result x < 4M gives (x + qM)/R <= M, which is congruent to 2^(M - 1): M passes the test if this is 1.
//
// The IFMA instructions only read the lower 52 bits of their operands, so the limbs of x, of the modulus and the quotient digits are always
// fully normalized (< 2^52). The arrays of limbs are followed by 4 zero limbs, which lets the loops that process four rows at once run past
// the end of the numbers without special cases.

#include "fermat52.hpp"

#if defined(__AVX512F__) && defined(__AVX512IFMA__)
#include <cstring>
#include <gmp.h>
#include <immintrin.h>

namespace {
constexpr int lanes(fermatTest52BatchSize);
constexpr int limbBits(52);
constexpr uint64_t limbMask((1ULL << limbBits) - 1ULL);
constexpr int maxWords64(fermatTest52MaxWords/2);
constexpr int maxLimbs((32*fermatTest52MaxWords + 4 + limbBits - 1)/limbBits + 3); // Limbs for the largest numbers with 4 extra bits (R >= 16M), with some margin for the minimum limb count
constexpr int padding(4); // Zero limbs after the numbers
constexpr int windowBits(5); // Number of leading bits of the exponent that are taken in account by the initial value rather than by squarings
// A column accumulates less than 2n partial products for the off-diagonal part of the square once doubled, 2 for the diagonal and 2n for the reduction, each < 2^52, plus carries. It is then doubled once more.
static_assert(4ULL*maxLimbs + 4ULL < 1024ULL, "Columns could overflow");

inline __m512i lo(const __m512i sum, const __m512i a, const __m512i b) {return _mm512_madd52lo_epu64(sum, a, b);} // sum + lower 52 bits of a*b
inline __m512i hi(const __m512i sum, const __m512i a, const __m512i b) {return _mm512_madd52hi_epu64(sum, a, b);} // sum + upper 52 bits of a*b
inline __m512i add(const __m512i a, const __m512i b) {return _mm512_add_epi64(a, b);}

// Returns count (at most 63) bits of a number given as length 64 bit words, starting at the given bit position.
inline uint64_t extractBits(const uint64_t* words, const int length, const int position, const int count) {
	const int w(position >> 6), offset(position & 63);
	if (w >= length)
		return 0ULL;
	uint64_t value(words[w] >> offset);
	if (offset + count > 64 && w + 1 < length)
		value |= words[w + 1] << (64 - offset);
	return value & ((1ULL << count) - 1ULL);
}

// t = x^2, with t having 2n columns that are not normalized (no carry is propagated). x has n limbs followed by 4 zero limbs, t must have room for 2n + 4 columns.
// Uses that x^2 = sum of x_i^2*B^(2i) + 2*(sum over i < j of x_i*x_j*B^(i + j)), so each product of two different limbs is only computed once.
// The product x_i*x_j adds its lower half to the column i + j and its upper half to the column i + j + 1.
// Rows are processed four at a time as long as possible, so a column of t is loaded and stored once for up to eight partial products.
inline void square(__m512i* __restrict t, const __m512i* __restrict x, const int n) {
	const __m512i zero(_mm512_setzero_si512());
	for (int k(0) ; k < 2*n + padding ; k++)
		t[k] = zero;
	int i(0);
	for ( ; i + 4 <= n ; i += 4) {
		const __m512i x0(x[i]), x1(x[i + 1]), x2(x[i + 2]), x3(x[i + 3]);
		__m512i* __restrict ti(t + i); // ti[k] is the column i + k, which gets the lower half of x0*x[k], x1*x[k - 1]... and the upper half of x0*x[k - 1], x1*x[k - 2]...
		ti[i + 1] = lo(ti[i + 1], x0, x1);
		ti[i + 2] = hi(lo(ti[i + 2], x0, x2), x0, x1);
		ti[i + 3] = lo(hi(lo(ti[i + 3], x0, x3), x0, x2), x1, x2);
		ti[i + 4] = hi(lo(hi(lo(ti[i + 4], x0, x[i + 4]), x0, x3), x1, x3), x1, x2);
		ti[i + 5] = lo(hi(lo(hi(lo(ti[i + 5], x0, x[i + 5]), x0, x[i + 4]), x1, x[i + 4]), x1, x3), x2, x3);
		ti[i + 6] = hi(lo(hi(lo(hi(lo(ti[i + 6], x0, x[i + 6]), x0, x[i + 5]), x1, x[i + 5]), x1, x[i + 4]), x2, x[i + 4]), x2, x3);
		ti[i + 7] = lo(hi(lo(hi(lo(hi(lo(ti[i + 7], x0, x[i + 7]), x0, x[i + 6]), x1, x[i + 6]), x1, x[i + 5]), x2, x[i + 5]), x2, x[i + 4]), x3, x[i + 4]);
		for (int k(i + 8) ; k < n + 4 ; k++)
			ti[k] = hi(lo(hi(lo(hi(lo(hi(lo(ti[k], x0, x[k]), x0, x[k - 1]), x1, x[k - 1]), x1, x[k - 2]), x2, x[k - 2]), x2, x[k - 3]), x3, x[k - 3]), x3, x[k - 4]);
	}
	for ( ; i + 1 < n ; i++) {
		const __m512i x0(x[i]);
		__m512i* __restrict ti(t + i);
		ti[i + 1] = lo(ti[i + 1], x0, x[i + 1]);
		for (int k(i + 2) ; k <= n ; k++)
			ti[k] = hi(lo(ti[k], x0, x[k]), x0, x[k - 1]);
	}
	for (int j(0) ; j < n ; j++) {
		const __m512i xj(x[j]);
		t[2*j] = lo(add(t[2*j], t[2*j]), xj, xj);
		t[2*j + 1] = hi(add(t[2*j + 1], t[2*j + 1]), xj, xj);
	}
}

// Montgomery Reduction: adds the multiple of the modulus m that makes t divisible by B^n, after which the columns n to 2n - 1 of t hold t/B^n (not normalized).
// mInv is -1/m modulo B. m has n limbs followed by 4 zero limbs. Rows are processed four at a time as long as possible.
inline void reduce(__m512i* __restrict t, const __m512i* __restrict m, const __m512i mInv, const int n) {
	const __m512i zero(_mm512_setzero_si512());
	const __m512i m0(m[0]), m1(m[1]), m2(m[2]), m3(m[3]);
	int i(0);
	for ( ; i + 4 <= n ; i += 4) {
		__m512i* __restrict ti(t + i); // ti[k] is the column i + k
		// The quotient digits depend on each other: the terms that are known first are added first to keep this dependency chain short.
		const __m512i t0(ti[0]);
		const __m512i q0(lo(zero, t0, mInv));
		const __m512i carry0(_mm512_srli_epi64(lo(t0, q0, m0), limbBits));
		const __m512i t1(add(hi(lo(ti[1], q0, m1), q0, m0), carry0));
		const __m512i q1(lo(zero, t1, mInv));
		const __m512i carry1(_mm512_srli_epi64(lo(t1, q1, m0), limbBits));
		const __m512i t2(add(hi(lo(hi(lo(ti[2], q0, m2), q0, m1), q1, m1), q1, m0), carry1));
		const __m512i q2(lo(zero, t2, mInv));
		const __m512i carry2(_mm512_srli_epi64(lo(t2, q2, m0), limbBits));
		const __m512i t3(add(hi(lo(hi(lo(hi(lo(ti[3], q0, m3), q0, m2), q1, m2), q1, m1), q2, m1), q2, m0), carry2));
		const __m512i q3(lo(zero, t3, mInv));
		const __m512i carry3(_mm512_srli_epi64(lo(t3, q3, m0), limbBits));
		ti[4] = add(hi(lo(hi(lo(hi(lo(hi(lo(ti[4], q0, m[4]), q0, m3), q1, m3), q1, m2), q2, m2), q2, m1), q3, m1), q3, m0), carry3);
		for (int k(5) ; k < n + 4 ; k++)
			ti[k] = hi(lo(hi(lo(hi(lo(hi(lo(ti[k], q0, m[k]), q0, m[k - 1]), q1, m[k - 1]), q1, m[k - 2]), q2, m[k - 2]), q2, m[k - 3]), q3, m[k - 3]), q3, m[k - 4]);
	}
	for ( ; i < n ; i++) {
		__m512i* __restrict ti(t + i);
		const __m512i t0(ti[0]);
		const __m512i q0(lo(zero, t0, mInv));
		const __m512i carry0(_mm512_srli_epi64(lo(t0, q0, m0), limbBits));
		ti[1] = add(hi(lo(ti[1], q0, m1), q0, m0), carry0);
		for (int k(2) ; k <= n ; k++)
			ti[k] = hi(lo(ti[k], q0, m[k]), q0, m[k - 1]);
	}
}

// Sets x to the value held by the columns n to 2n - 1 of t, doubled in the lanes where doubling is 1 (and 0 elsewhere), with fully normalized limbs (< 2^52).
// The carries are propagated from a limb to the next one, which is a short dependency chain (an addition and a shift per limb) compared to the rest of the work.
inline void normalize(__m512i* __restrict x, const __m512i* __restrict t, const __m512i doubling, const int n) {
	const __m512i mask(_mm512_set1_epi64(limbMask));
	__m512i carry(_mm512_setzero_si512());
	for (int j(0) ; j < n ; j++) {
		const __m512i value(add(_mm512_sllv_epi64(t[n + j], doubling), carry));
		x[j] = _mm512_and_si512(value, mask);
		carry = _mm512_srli_epi64(value, limbBits);
	}
	// The value is < 4M <= B^n/4, so there is no carry left.
}
}

bool fermatTest52(const int nWords, const int listSize, const uint32_t* numbers, uint32_t* isPrime) {
	if (nWords < 1 || nWords > fermatTest52MaxWords || listSize < 0 || listSize % lanes != 0)
		return false;
	const int words64((nWords + 1)/2);
	alignas(64) __m512i m[maxLimbs + padding], x[maxLimbs + padding], t[2*maxLimbs + 2*padding], exponent[maxWords64];
	alignas(64) uint64_t mLimbs[maxLimbs + padding][lanes], xLimbs[maxLimbs + padding][lanes], exponentWords[maxWords64][lanes], mInvs[lanes], lane[lanes];
	uint64_t modulus[lanes][maxWords64];
	mp_limb_t numerator[maxWords64 + 8], quotient[maxWords64 + 8], remainder[maxWords64 + 8];
	int lengths[lanes];
	bool even[lanes];
	const __m512i zero(_mm512_setzero_si512()), one(_mm512_set1_epi64(1));

	for (int first(0) ; first < listSize ; first += lanes) {
		// Get the numbers as 64 bit words and their size. An even number can never pass the test and has no Montgomery Inverse: it is made odd for the computations and its result is discarded.
		int bits(1);
		for (int l(0) ; l < lanes ; l++) {
			memset(modulus[l], 0, sizeof(modulus[l]));
			memcpy(modulus[l], numbers + static_cast<size_t>(first + l)*nWords, 4*static_cast<size_t>(nWords));
			even[l] = (modulus[l][0] & 1ULL) == 0ULL;
			modulus[l][0] |= 1ULL;
			lengths[l] = words64;
			while (lengths[l] > 1 && modulus[l][lengths[l] - 1] == 0ULL)
				lengths[l]--;
			const int laneBits(64*lengths[l] - __builtin_clzll(modulus[l][lengths[l] - 1]));
			if (laneBits > bits)
				bits = laneBits;
		}
		int n((bits + 4 + limbBits - 1)/limbBits);
		if (n < 4)
			n = 4;
		const int window(bits < windowBits ? bits : windowBits);

		for (int l(0) ; l < lanes ; l++) {
			for (int j(0) ; j < n ; j++)
				mLimbs[j][l] = extractBits(modulus[l], words64, limbBits*j, limbBits);
			// -1/M modulo 2^52 with Newton Iterations, each doubling the number of correct bits (an odd number is its own inverse modulo 8).
			uint64_t inverse(modulus[l][0]);
			for (int i(0) ; i < 5 ; i++)
				inverse *= 2ULL - modulus[l][0]*inverse;
			mInvs[l] = (0ULL - inverse) & limbMask;
			// The exponent is M - 1.
			for (int w(0) ; w < words64 ; w++)
				exponentWords[w][l] = modulus[l][w];
			exponentWords[0][l] &= ~1ULL;
			// Initial value: 2^v in Montgomery Form, which is 2^v*R mod M, v being the value of the leading bits of the exponent.
			modulus[l][0] &= ~1ULL;
			const uint64_t v(extractBits(modulus[l], words64, bits - window, window));
			modulus[l][0] |= 1ULL;
			const int shift(static_cast<int>(v) + limbBits*n), numeratorLength(shift/64 + 1);
			memset(numerator, 0, sizeof(mp_limb_t)*numeratorLength);
			numerator[shift/64] = 1ULL << (shift % 64);
			mpn_tdiv_qr(quotient, remainder, 0, numerator, numeratorLength, modulus[l], lengths[l]);
			for (int j(0) ; j < n ; j++)
				xLimbs[j][l] = extractBits(remainder, lengths[l], limbBits*j, limbBits);
		}
		for (int j(0) ; j < n ; j++) {
			m[j] = _mm512_load_si512(mLimbs[j]);
			x[j] = _mm512_load_si512(xLimbs[j]);
		}
		for (int j(n) ; j < n + padding ; j++) {
			m[j] = zero;
			x[j] = zero;
		}
		for (int w(0) ; w < words64 ; w++)
			exponent[w] = _mm512_load_si512(exponentWords[w]);
		const __m512i mInv(_mm512_load_si512(mInvs));

		// Square and Multiply for the remaining bits of the exponent, from the most to the least significant one. The multiplication by the base is a doubling.
		for (int b(bits - window - 1) ; b >= 0 ; b--) {
			const __m512i doubling(_mm512_and_si512(_mm512_srl_epi64(exponent[b >> 6], _mm_cvtsi32_si128(b & 63)), one));
			square(t, x, n);
			reduce(t, m, mInv, n);
			normalize(x, t, doubling, n);
		}

		// Get out of the Montgomery Form, which gives a value <= M congruent to 2^(M - 1), and check if it is 1.
		for (int j(0) ; j < n ; j++)
			t[j] = x[j];
		for (int j(n) ; j < 2*n + padding ; j++)
			t[j] = zero;
		reduce(t, m, mInv, n);
		uint64_t carries[lanes] = {};
		bool isOne[lanes];
		for (int l(0) ; l < lanes ; l++)
			isOne[l] = true;
		for (int j(0) ; j < n ; j++) {
			_mm512_store_si512(lane, t[n + j]);
			for (int l(0) ; l < lanes ; l++) {
				const uint64_t value(lane[l] + carries[l]);
				carries[l] = value >> limbBits;
				if ((value & limbMask) != (j == 0 ? 1ULL : 0ULL))
					isOne[l] = false;
			}
		}
		for (int l(0) ; l < lanes ; l++)
			isPrime[first + l] = (isOne[l] && carries[l] == 0ULL && !even[l]) ? 1U : 0U;
	}
	return true;
}
#else
bool fermatTest52(const int, const int, const uint32_t*, uint32_t*) {return false;}
#endif
