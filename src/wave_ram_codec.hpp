// Sparse 16 KiB page codec for SWP30B sample memory (wave_ram) and 64-bit FNV-1a integrity hashing.
//
// Each non-zero page of little-endian 16-bit samples is losslessly transformed with a 2nd-order modular delta
// predictor, ZigZag unsigned mapping, and high/low byte-plane split so empty SIMM memory costs zero bytes and
// loaded 16-bit PCM compresses cleanly under zlib with zero external dependencies.
#pragma once

#include <cstddef>
#include <cstdint>

namespace rs7000lcd { class StateIO; }

namespace a4000 {

inline constexpr size_t kWaveRamPageBytes = 16384;
inline constexpr uint8_t kWaveRamModeDelta2Split = 1;

uint64_t fnv1a_64(const uint8_t *data, size_t size);
void encode_wave_ram(const uint8_t *data, size_t size, rs7000lcd::StateIO &s);
bool decode_wave_ram(uint8_t *dst, size_t expected_size, rs7000lcd::StateIO &s);

}  // namespace a4000
