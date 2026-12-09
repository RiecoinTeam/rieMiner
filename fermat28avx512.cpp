// (c) 2026 rieMiner contributors
// Batched base 2 Fermat Test using AVX-512 F with 28 bit limbs and delayed carries: same algorithm as in fermat28.cpp, with eight numbers per batch instead of four.
// For processors with AVX-512 but without the IFMA instructions (Skylake-X, Cascade Lake...).
//
// Eight numbers are tested at once, one per 64 bit lane of the 512 bit registers. Each number is split in limbs of 28 bits, so the product of
// two limbs fits in 56 bits and many of them can be summed in a 64 bit lane before any carry has to be propagated. A multiplication step is
// then just a vpmuludq followed by a vpaddq, without the carry handling that is needed after every single product when using full 32 bit limbs.
//
// The modular squarings use the Montgomery Reduction with R = 2^(28n), n being the number of limbs. n is chosen such that R >= 16M for a
// modulus M, so that values can be kept below 4M without ever needing a comparison or a conditional subtraction:
//   * the Montgomery Squaring of x < 4M gives (x^2 + qM)/R < 16M^2/R + M <= 2M;
//   * as the base is 2, the multiplication of the square and multiply algorithm is a doubling, which gives a value < 4M.
// At the end, a Montgomery Reduction of the result x < 4M gives (x + qM)/R <= M, which is congruent to 2^(M - 1): M passes the test if this is 1.

#include "fermat28.hpp"

#if defined(__AVX512F__)
#include <cstring>
#include <gmp.h>
#include <immintrin.h>

namespace {
constexpr int lanes(fermatTest28Avx512BatchSize);
constexpr int limbBits(28);
constexpr uint64_t limbMask((1ULL << limbBits) - 1ULL);
constexpr int maxWords64(fermatTest28MaxWords/2);
constexpr int maxLimbs(((32*fermatTest28MaxWords + 4 + limbBits - 1)/limbBits + 1) & ~1); // Limbs for the largest numbers with 4 extra bits (R >= 16M), rounded up to an even number
constexpr int windowBits(5); // Number of leading bits of the exponent that are taken in account by the initial value rather than by squarings
// A column of the product accumulates at most maxLimbs products for the squaring and maxLimbs for the reduction, each < 2^56 (plus a negligible excess as limbs are only almost normalized), and a carry.
static_assert(2ULL*maxLimbs < 250ULL, "Columns could overflow, the limbs must be made smaller");

inline __m512i mul(const __m512i a, const __m512i b) {return _mm512_mul_epu32(a, b);} // Product of the lower 32 bits of each lane
inline __m512i add(const __m512i a, const __m512i b) {return _mm512_add_epi64(a, b);}

// Returns count (at most 32) bits of a number given as length 64 bit words, starting at the given bit position.
inline uint64_t extractBits(const uint64_t* words, const int length, const int position, const int count) {
	const int w(position >> 6), offset(position & 63);
	if (w >= length)
		return 0ULL;
	uint64_t value(words[w] >> offset);
	if (offset + count > 64 && w + 1 < length)
		value |= words[w + 1] << (64 - offset);
	return value & ((1ULL << count) - 1ULL);
}

// t = x^2, with t having 2n + 1 columns that are not normalized (no carry is propagated). y is scratch space for n limbs. n must be even and at least 4.
// Uses that x^2 = sum of x_i^2*B^(2i) + sum over i < j of x_i*(2x_j)*B^(i + j), so each product of two different limbs is only computed once.
// Rows are processed four at a time as long as possible (then two at a time), so a column of t is loaded and stored once for up to four products.
inline void square(__m512i* __restrict t, const __m512i* __restrict x, __m512i* __restrict y, const int n) {
	const __m512i zero(_mm512_setzero_si512());
	for (int j(0) ; j < n ; j++)
		y[j] = add(x[j], x[j]);
	for (int k(0) ; k <= 2*n ; k++)
		t[k] = zero;
	int i(0);
	for ( ; i + 8 <= n ; i += 4) {
		const __m512i x0(x[i]), x1(x[i + 1]), x2(x[i + 2]), x3(x[i + 3]);
		__m512i* __restrict ti(t + i); // ti[j] is the column i + j
		ti[i] = add(ti[i], mul(x0, x0));
		ti[i + 1] = add(ti[i + 1], mul(x0, y[i + 1]));
		ti[i + 2] = add(ti[i + 2], add(mul(x0, y[i + 2]), mul(x1, x1)));
		ti[i + 3] = add(ti[i + 3], add(mul(x0, y[i + 3]), mul(x1, y[i + 2])));
		ti[i + 4] = add(ti[i + 4], add(add(mul(x0, y[i + 4]), mul(x1, y[i + 3])), mul(x2, x2)));
		ti[i + 5] = add(ti[i + 5], add(add(mul(x0, y[i + 5]), mul(x1, y[i + 4])), mul(x2, y[i + 3])));
		ti[i + 6] = add(ti[i + 6], add(add(mul(x0, y[i + 6]), mul(x1, y[i + 5])), add(mul(x2, y[i + 4]), mul(x3, x3))));
		for (int j(i + 7) ; j < n ; j++)
			ti[j] = add(ti[j], add(add(mul(x0, y[j]), mul(x1, y[j - 1])), add(mul(x2, y[j - 2]), mul(x3, y[j - 3]))));
		ti[n] = add(ti[n], add(add(mul(x1, y[n - 1]), mul(x2, y[n - 2])), mul(x3, y[n - 3])));
		ti[n + 1] = add(ti[n + 1], add(mul(x2, y[n - 1]), mul(x3, y[n - 2])));
		ti[n + 2] = add(ti[n + 2], mul(x3, y[n - 1]));
	}
	for ( ; i + 2 < n ; i += 2) {
		const __m512i x0(x[i]), x1(x[i + 1]);
		__m512i* __restrict ti(t + i); // ti[j] is the column i + j
		ti[i] = add(ti[i], mul(x0, x0));
		ti[i + 1] = add(ti[i + 1], mul(x0, y[i + 1]));
		ti[i + 2] = add(ti[i + 2], add(mul(x0, y[i + 2]), mul(x1, x1)));
		for (int j(i + 3) ; j < n ; j++)
			ti[j] = add(ti[j], add(mul(x0, y[j]), mul(x1, y[j - 1])));
		ti[n] = add(ti[n], mul(x1, y[n - 1]));
	}
	const __m512i x0(x[n - 2]), x1(x[n - 1]);
	t[2*n - 4] = add(t[2*n - 4], mul(x0, x0));
	t[2*n - 3] = add(t[2*n - 3], mul(x0, y[n - 1]));
	t[2*n - 2] = add(t[2*n - 2], mul(x1, x1));
}

// Montgomery Reduction: adds the multiple of the modulus m that makes t divisible by B^n, after which the columns n to 2n - 1 of t hold t/B^n (not normalized).
// mInv is -1/m modulo B. n must be even and at least 6. Rows are processed four at a time (then two at a time for the last two if n is not a multiple of 4).
inline void reduce(__m512i* __restrict t, const __m512i* __restrict m, const __m512i mInv, const int n) {
	const __m512i mask(_mm512_set1_epi64(limbMask));
	const __m512i m0(m[0]), m1(m[1]), m2(m[2]), m3(m[3]);
	int i(0);
	for ( ; i + 4 <= n ; i += 4) {
		__m512i* __restrict ti(t + i); // ti[j] is the column i + j
		const __m512i t0(ti[0]);
		const __m512i q0(_mm512_and_si512(mul(t0, mInv), mask));
		const __m512i carry0(_mm512_srli_epi64(add(t0, mul(q0, m0)), limbBits));
		const __m512i t1(add(add(ti[1], mul(q0, m1)), carry0));
		const __m512i q1(_mm512_and_si512(mul(t1, mInv), mask));
		const __m512i carry1(_mm512_srli_epi64(add(t1, mul(q1, m0)), limbBits));
		const __m512i t2(add(add(ti[2], carry1), add(mul(q0, m2), mul(q1, m1))));
		const __m512i q2(_mm512_and_si512(mul(t2, mInv), mask));
		const __m512i carry2(_mm512_srli_epi64(add(t2, mul(q2, m0)), limbBits));
		const __m512i t3(add(add(ti[3], carry2), add(add(mul(q0, m3), mul(q1, m2)), mul(q2, m1))));
		const __m512i q3(_mm512_and_si512(mul(t3, mInv), mask));
		const __m512i carry3(_mm512_srli_epi64(add(t3, mul(q3, m0)), limbBits));
		ti[4] = add(add(ti[4], carry3), add(add(mul(q0, m[4]), mul(q1, m3)), add(mul(q2, m2), mul(q3, m1))));
		for (int j(5) ; j < n ; j++)
			ti[j] = add(ti[j], add(add(mul(q0, m[j]), mul(q1, m[j - 1])), add(mul(q2, m[j - 2]), mul(q3, m[j - 3]))));
		ti[n] = add(ti[n], add(add(mul(q1, m[n - 1]), mul(q2, m[n - 2])), mul(q3, m[n - 3])));
		ti[n + 1] = add(ti[n + 1], add(mul(q2, m[n - 1]), mul(q3, m[n - 2])));
		ti[n + 2] = add(ti[n + 2], mul(q3, m[n - 1]));
	}
	for ( ; i < n ; i += 2) {
		__m512i* __restrict ti(t + i); // ti[j] is the column i + j
		const __m512i t0(ti[0]);
		const __m512i q0(_mm512_and_si512(mul(t0, mInv), mask));
		const __m512i carry0(_mm512_srli_epi64(add(t0, mul(q0, m0)), limbBits));
		const __m512i t1(add(add(ti[1], mul(q0, m1)), carry0));
		const __m512i q1(_mm512_and_si512(mul(t1, mInv), mask));
		const __m512i carry1(_mm512_srli_epi64(add(t1, mul(q1, m0)), limbBits));
		ti[2] = add(add(ti[2], carry1), add(mul(q0, m2), mul(q1, m1)));
		for (int j(3) ; j < n ; j++)
			ti[j] = add(ti[j], add(mul(q0, m[j]), mul(q1, m[j - 1])));
		ti[n] = add(ti[n], mul(q1, m[n - 1]));
	}
}

// Sets x to the value held by the columns n to 2n - 1 of t, doubled in the lanes where doubling is 1 (and 0 elsewhere), with limbs that are almost normalized (< 2^28 + 2^10).
// Two rounds of carries are needed for this: the first one, done before the doubling so it cannot overflow, leaves limbs < 2^36, and the second one finishes the job.
inline void normalize(__m512i* __restrict x, const __m512i* __restrict t, const __m512i doubling, const int n) {
	const __m512i mask(_mm512_set1_epi64(limbMask));
	__m512i tPrevious(t[n]);
	__m512i uPrevious(_mm512_sllv_epi64(_mm512_and_si512(tPrevious, mask), doubling));
	x[0] = _mm512_and_si512(uPrevious, mask);
	for (int j(1) ; j < n - 1 ; j++) {
		const __m512i tCurrent(t[n + j]);
		const __m512i u(_mm512_sllv_epi64(add(_mm512_and_si512(tCurrent, mask), _mm512_srli_epi64(tPrevious, limbBits)), doubling));
		x[j] = add(_mm512_and_si512(u, mask), _mm512_srli_epi64(uPrevious, limbBits));
		uPrevious = u;
		tPrevious = tCurrent;
	}
	// Nothing is lost by not masking the most significant limb: the value is < 4M < B^n/4.
	const __m512i u(_mm512_sllv_epi64(add(t[2*n - 1], _mm512_srli_epi64(tPrevious, limbBits)), doubling));
	x[n - 1] = add(u, _mm512_srli_epi64(uPrevious, limbBits));
}
}

bool fermatTest28Avx512(const int nWords, const int listSize, const uint32_t* numbers, uint32_t* isPrime) {
	if (nWords < 1 || nWords > fermatTest28MaxWords || listSize < 0 || listSize % lanes != 0)
		return false;
	const int words64((nWords + 1)/2);
	alignas(64) __m512i m[maxLimbs], x[maxLimbs], y[maxLimbs], t[2*maxLimbs + 2], exponent[maxWords64];
	alignas(64) uint64_t lane[lanes];
	uint64_t modulus[lanes][maxWords64], exponentWords[lanes][maxWords64], mLimbs[lanes][maxLimbs], xLimbs[lanes][maxLimbs], mInvs[lanes];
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
		n = (n + 1) & ~1;
		if (n < 6)
			n = 6;
		const int window(bits < windowBits ? bits : windowBits);

		for (int l(0) ; l < lanes ; l++) {
			for (int j(0) ; j < n ; j++)
				mLimbs[l][j] = extractBits(modulus[l], words64, limbBits*j, limbBits);
			// -1/M modulo 2^28 with Newton Iterations, each doubling the number of correct bits (an odd number is its own inverse modulo 8).
			uint64_t inverse(modulus[l][0]);
			for (int i(0) ; i < 4 ; i++)
				inverse *= 2ULL - modulus[l][0]*inverse;
			mInvs[l] = (0ULL - inverse) & limbMask;
			// The exponent is M - 1.
			memcpy(exponentWords[l], modulus[l], sizeof(exponentWords[l]));
			exponentWords[l][0] &= ~1ULL;
			// Initial value: 2^v in Montgomery Form, which is 2^v*R mod M, v being the value of the leading bits of the exponent.
			const uint64_t v(extractBits(exponentWords[l], words64, bits - window, window));
			const int shift(static_cast<int>(v) + limbBits*n), numeratorLength(shift/64 + 1);
			memset(numerator, 0, sizeof(mp_limb_t)*numeratorLength);
			numerator[shift/64] = 1ULL << (shift % 64);
			mpn_tdiv_qr(quotient, remainder, 0, numerator, numeratorLength, modulus[l], lengths[l]);
			for (int j(0) ; j < n ; j++)
				xLimbs[l][j] = extractBits(remainder, lengths[l], limbBits*j, limbBits);
		}
		for (int j(0) ; j < n ; j++) {
			m[j] = _mm512_set_epi64(mLimbs[7][j], mLimbs[6][j], mLimbs[5][j], mLimbs[4][j], mLimbs[3][j], mLimbs[2][j], mLimbs[1][j], mLimbs[0][j]);
			x[j] = _mm512_set_epi64(xLimbs[7][j], xLimbs[6][j], xLimbs[5][j], xLimbs[4][j], xLimbs[3][j], xLimbs[2][j], xLimbs[1][j], xLimbs[0][j]);
		}
		for (int w(0) ; w < words64 ; w++)
			exponent[w] = _mm512_set_epi64(exponentWords[7][w], exponentWords[6][w], exponentWords[5][w], exponentWords[4][w], exponentWords[3][w], exponentWords[2][w], exponentWords[1][w], exponentWords[0][w]);
		const __m512i mInv(_mm512_set_epi64(mInvs[7], mInvs[6], mInvs[5], mInvs[4], mInvs[3], mInvs[2], mInvs[1], mInvs[0]));

		// Square and Multiply for the remaining bits of the exponent, from the most to the least significant one. The multiplication by the base is a doubling.
		for (int b(bits - window - 1) ; b >= 0 ; b--) {
			const __m512i doubling(_mm512_and_si512(_mm512_srl_epi64(exponent[b >> 6], _mm_cvtsi32_si128(b & 63)), one));
			square(t, x, y, n);
			reduce(t, m, mInv, n);
			normalize(x, t, doubling, n);
		}

		// Get out of the Montgomery Form, which gives a value <= M congruent to 2^(M - 1), and check if it is 1.
		for (int j(0) ; j < n ; j++)
			t[j] = x[j];
		for (int j(n) ; j <= 2*n ; j++)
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
bool fermatTest28Avx512(const int, const int, const uint32_t*, uint32_t*) {return false;}
#endif
