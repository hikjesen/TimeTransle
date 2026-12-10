#pragma once
#include <cstdint>
#include <span>
#include <vector>

namespace timetransle::core {
using Byte = std::uint8_t;
using Bytes = std::span<const Byte>;
using Buffer = std::vector<Byte>;
constexpr std::size_t page_size = 4096;

enum class Kind : Byte { ZeroPage, UniformPage, RawPage, Lz4Block };
struct Block {
    Kind kind{};
    Buffer payload;
};

// The caller owns the decoded length. Uniform payload length selects period 1 or 4.
Block encode(Bytes input);
bool decode(Kind kind, Bytes payload, std::span<Byte> output);
Block encode_delta(Bytes input, Bytes baseline);
bool decode_delta(Kind kind, Bytes payload, Bytes baseline, std::span<Byte> output);
} // namespace timetransle::core
