#include "page_codec.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>

namespace timetransle::core {
namespace {
void extension(Buffer& out, std::size_t n) {
    while (n >= 255) {
        out.push_back(255);
        n -= 255;
    }
    out.push_back(static_cast<Byte>(n));
}

void sequence(Buffer& out, Bytes literals, std::size_t distance, std::size_t match) {
    const auto length = distance ? match - 4 : 0;
    out.push_back(static_cast<Byte>((std::min<std::size_t>(15, literals.size()) << 4) |
                                     std::min<std::size_t>(15, length)));
    if (literals.size() >= 15) extension(out, literals.size() - 15);
    out.insert(out.end(), literals.begin(), literals.end());
    if (!distance) return;
    out.push_back(static_cast<Byte>(distance));
    out.push_back(static_cast<Byte>(distance >> 8));
    if (length >= 15) extension(out, length - 15);
}

Buffer compress(Bytes data) {
    // Direct two-byte prefix index. A candidate is always compared byte for byte.
    std::array<std::size_t, 1024> positions{};
    Buffer out;
    std::size_t anchor = 0, pos = 0, misses = 0;
    while (data.size() - pos >= 12) {
        const auto key = data[pos] | ((data[pos + 1] & 3U) << 8);
        const auto previous = positions[key];
        positions[key] = pos + 1;
        if (!previous || pos - (previous - 1) > 65535 ||
            std::memcmp(data.data() + previous - 1, data.data() + pos, 4)) {
            pos += std::min<std::size_t>(8, 1 + misses++ / 64);
            continue;
        }
        const auto origin = previous - 1;
        const auto limit = data.size() - pos - 5;
        std::size_t length = 4;
        while (limit - length >= 8 &&
               !std::memcmp(data.data() + origin + length, data.data() + pos + length, 8))
            length += 8;
        while (length < limit && data[origin + length] == data[pos + length]) ++length;
        sequence(out, data.subspan(anchor, pos - anchor), pos - origin, length);
        pos += length;
        anchor = pos;
        misses = 0;
    }
    sequence(out, data.subspan(anchor), 0, 0);
    return out;
}

bool expand(Bytes in, std::span<Byte> out) {
    std::size_t src = 0, dst = 0;
    auto length = [&](std::size_t& n) {
        if (n != 15) return true;
        for (;;) {
            if (src == in.size()) return false;
            const auto v = in[src++];
            if (n > out.size() || v > out.size() - n) return false;
            n += v;
            if (v < 255) return true;
        }
    };
    while (src < in.size()) {
        const auto token = in[src++];
        std::size_t n = token >> 4;
        if (!length(n) || n > in.size() - src || n > out.size() - dst) return false;
        if (n) std::memcpy(out.data() + dst, in.data() + src, n);
        src += n;
        dst += n;
        if (src == in.size()) return dst == out.size();
        if (in.size() - src < 2) return false;
        const auto distance = static_cast<std::size_t>(in[src]) | (std::size_t(in[src+1]) << 8);
        src += 2;
        n = token & 15U;
        if (!distance || distance > dst || !length(n) ||
            out.size() - dst < 4 || n > out.size() - dst - 4) return false;
        n += 4;
        auto* p = out.data() + dst;
        if (distance == 1) std::memset(p, p[-1], n);
        else {
            // Double the initialized prefix for overlapping matches.
            auto first = std::min(n, distance);
            std::memcpy(p, p - distance, first);
            while (first < n) {
                const auto step = std::min(first, n - first);
                std::memcpy(p + first, p, step);
                first += step;
            }
        }
        dst += n;
    }
    return false;
}
} // namespace

Block encode(Bytes in) {
    if (in.empty()) return {};
    if (in.size() == 1 || !std::memcmp(in.data(), in.data()+1, in.size()-1))
        return in.front() ? Block{Kind::UniformPage,{in.front()}} : Block{};
    if (in.size() > 4 && !std::memcmp(in.data(), in.data()+4, in.size()-4))
        return {Kind::UniformPage, Buffer(in.begin(), in.begin()+4)};
    auto compressed = compress(in);
    if (compressed.size() < in.size()) return {Kind::Lz4Block, std::move(compressed)};
    return {Kind::RawPage, Buffer(in.begin(), in.end())};
}

bool decode(Kind kind, Bytes payload, std::span<Byte> out) {
    switch (kind) {
    case Kind::ZeroPage:
        if (!payload.empty()) return false;
        std::fill(out.begin(),out.end(),0);
        return true;
    case Kind::UniformPage:
        if (payload.size() == 1) std::fill(out.begin(),out.end(),payload.front());
        else if (payload.size() == 4) {
            for (std::size_t i=0; i<out.size(); ++i) out[i]=payload[i%4];
        } else return false;
        return true;
    case Kind::RawPage:
        if (payload.size()!=out.size()) return false;
        std::copy(payload.begin(),payload.end(),out.begin());
        return true;
    case Kind::Lz4Block: return expand(payload,out);
    }
    return false;
}

Block encode_delta(Bytes in, Bytes base) {
    if (in.size()!=base.size()) throw std::invalid_argument("delta length");
    Buffer delta(in.size());
    for (std::size_t i=0; i<in.size(); ++i) delta[i]=in[i]^base[i];
    return encode(delta);
}
bool decode_delta(Kind k, Bytes payload, Bytes base, std::span<Byte> out) {
    if (base.size()!=out.size()) return false;
    if (!base.empty() && base.data()==out.data()) {
        Buffer diff(out.size());
        if (!decode(k,payload,diff)) return false;
        for (std::size_t i=0; i<out.size(); ++i) out[i]^=diff[i];
        return true;
    }
    if (!decode(k,payload,out)) return false;
    for (std::size_t i=0; i<out.size(); ++i) out[i]^=base[i];
    return true;
}
} // namespace timetransle::core
