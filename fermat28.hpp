// (c) 2026 rieMiner contributors
// Batched base 2 Fermat Test using AVX2 with 28 bit limbs and delayed carries, see fermat28.cpp.

#ifndef HEADER_fermat28_hpp
#define HEADER_fermat28_hpp

#include <cstdint>

// Number of candidates that must be given at once to fermatTest28 (or a multiple of it).
constexpr int fermatTest28BatchSize(4);
// Largest supported size of the numbers, in 32 bit words.
constexpr int fermatTest28MaxWords(64);

// Tests whether 2^(n - 1) ≡ 1 (mod n) for listSize odd numbers n, each given as nWords 32 bit words (least significant first), one after the other in numbers.
// listSize must be a multiple of fermatTest28BatchSize and nWords must be at most fermatTest28MaxWords. isPrime[i] is set to 1 if the i-th number passes the test, 0 otherwise.
// Returns false without testing anything if the arguments are not supported.
bool fermatTest28(const int nWords, const int listSize, const uint32_t* numbers, uint32_t* isPrime);

// Same test with AVX-512 F (eight numbers per batch), see fermat28avx512.cpp. Must only be called if the processor supports AVX-512 F.
constexpr int fermatTest28Avx512BatchSize(8);
bool fermatTest28Avx512(const int nWords, const int listSize, const uint32_t* numbers, uint32_t* isPrime);

#endif
