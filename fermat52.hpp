// (c) 2026 rieMiner contributors

#ifndef HEADER_fermat52_hpp
#define HEADER_fermat52_hpp

#include <cstdint>

// Batched base 2 Fermat Test using AVX-512 IFMA (52 bit limbs, delayed carries). Must only be called if the processor supports AVX-512 F and IFMA.
// numbers holds listSize numbers of nWords 32 bit words each (least significant word first), isPrime receives 1 for the numbers passing the test and 0 for the other ones.
// listSize must be a multiple of fermatTest52BatchSize and nWords at most fermatTest52MaxWords.
// Returns false without touching isPrime if the test is not available (not built with AVX-512 IFMA) or the parameters are not supported.
constexpr int fermatTest52BatchSize(8);
constexpr int fermatTest52MaxWords(64);
bool fermatTest52(const int nWords, const int listSize, const uint32_t* numbers, uint32_t* isPrime);

#endif
