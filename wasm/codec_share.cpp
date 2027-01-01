/// ===============================================================================================
/// @file      : codec_share.cpp                                           |
/// @copyright : 2026 LCMonteiro                                     __|   __ \    _` |   __|  _ \.
///                                                                 \__ \  | | |  (   |  |     __/
/// @author    : Luis Monteiro                                      ____/ _| |_| \__,_| _|   \___|
/// ===============================================================================================
/// WebAssembly entry points
///
///   A flat C interface over the codec, built as a WASI reactor so any wasm runtime can load it
///   (bindings in wasm/bindings).
///
///   cs_encode  data -> [magic|length|checksum|data|padding] split in `needed` frames, coded in
///              `total` frames
///   cs_decode  any `needed` independent coded frames + the same stamp -> data
///
///   The same in steps, with an encoder and a decoder living in the module:
///
///   cs_encoder_new, cs_encoder_pop, cs_encoder_free    frames of the data, as many as wanted
///   cs_decoder_new, cs_decoder_push, cs_decoder_pop,   frames one by one, until they are enough
///   cs_decoder_size, cs_decoder_free
///
///   Without the stamp used to encode, the frames do not decode (detected by the checksum).
/// ===============================================================================================

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "decoder.hpp"
#include "encoder.hpp"
#include "helpers/copy.hpp"

#define EXPORT(name) extern "C" __attribute__((export_name(#name)))

namespace {
using Vector    = std::vector<uint8_t>;
using Container = share::codec::container<Vector>;

/// errors
enum : int32_t {
    ERROR_ARGUMENT = -1, // invalid arguments
    ERROR_SHARES   = -2, // not enough independent frames
    ERROR_STAMP    = -3, // frames do not decode with this stamp (or are corrupted)
    ERROR_BUFFER   = -4, // output buffer too small
};

/// layout
constexpr uint32_t MAGIC       = 0x31305343; // "CS01"
constexpr uint32_t HEADER_SIZE = 3 * sizeof(uint32_t);
constexpr uint32_t SEED_SIZE   = sizeof(uint32_t);
constexpr uint32_t STAMP_SIZE  = 256 * 2;
constexpr uint32_t MAX_FRAMES  = 255;
constexpr uint32_t MAX_NEEDED  = 128;
constexpr uint32_t FULL_MERGE  = 16; // up to here every coded frame merges all data frames

/// fnv-1a checksum, in one or more steps
uint32_t checksum(const uint8_t* data, uint32_t size, uint32_t hash = 0x811c9dc5) {
    for (auto end = data + size; data != end; ++data)
        hash = (hash ^ *data) * 0x01000193;
    return hash;
}

/// data frames merged, at least, in each coded frame. Merging all of them takes too many tries
/// when they are many, a quarter is quick to find and any frame still mixes a lot of the data
uint32_t merges(uint32_t needed) {
    return needed <= FULL_MERGE ? needed : std::max(FULL_MERGE, needed / 4);
}

/// data frame size, a multiple of the word size (the gf8 operations work in words)
uint32_t data_frame_size(uint32_t size, uint32_t needed) {
    auto frame = (uint64_t{HEADER_SIZE} + size + needed - 1) / needed;
    return uint32_t((frame + sizeof(int) - 1) & ~uint64_t{sizeof(int) - 1});
}

/// stamp from its raw form: 256 pairs of (field, sparsity)
share::codec::token::shared::Stamp load_stamp(const uint8_t* raw) {
    auto stamp  = share::codec::token::Stamp(256);
    auto usable = 0;
    for (auto& density : stamp) {
        density.first  = *raw++;
        density.second = *raw++;
        // densities able to merge most of the frames, required to encode in a sane time
        usable += (__builtin_popcount(density.first) >= 3 && density.second >= 127);
    }
    if (usable < 32)
        return nullptr;
    return std::make_shared<const share::codec::token::Stamp>(std::move(stamp));
}

/// data split in `needed` frames, ready to be coded
class Encoder {
  public:
    Encoder(const uint8_t* data, uint32_t size, uint32_t needed, share::codec::token::shared::Stamp token)
      : needed_{needed}, frame_size_{data_frame_size(size, needed) + SEED_SIZE}, encoder_{needed, token} {
        auto header = Vector(HEADER_SIZE);
        auto it     = header.begin();
        it          = share::codec::helpers::copy(MAGIC, it);
        it          = share::codec::helpers::copy(size, it);
        it          = share::codec::helpers::copy(checksum(data, size), it);
        // header + data + padding, straight in the frames
        auto head = header.data(), head_end = head + header.size();
        auto body = data, body_end = data + size;
        for (auto i = uint32_t{0}; i < needed; ++i) {
            auto frame = Vector(data_frame_size(size, needed), 0);
            auto pos   = size_t{0};
            for (; pos < frame.size() && head != head_end; ++pos)
                frame[pos] = *head++;
            auto count = std::min(frame.size() - pos, size_t(body_end - body));
            std::copy(body, body + count, frame.begin() + pos);
            body += count;
            encoder_.push(std::move(frame));
        }
    }

    uint32_t frame_size() const { return frame_size_; }

    /// writes `total` new coded frames
    int32_t pop(uint32_t total, uint8_t* out, uint32_t cap) {
        if (uint64_t{cap} < uint64_t{total} * frame_size_ || !out)
            return ERROR_BUFFER;
        for (auto& frame : encoder_.pop(total, merges(needed_)))
            out = std::copy(frame.begin(), frame.end(), out);
        return int32_t(frame_size_);
    }

  private:
    uint32_t needed_;
    uint32_t frame_size_;
    share::codec::encoder<Vector> encoder_;
};

/// coded frames, until `needed` of them are independent
class Decoder {
  public:
    Decoder(uint32_t needed, uint32_t frame_size, share::codec::token::shared::Stamp token)
      : needed_{needed}, frame_size_{frame_size}, decoder_{needed, token} {}

    /// independent frames so far
    uint32_t size() { return uint32_t(decoder_.size()); }

    /// adds `total` coded frames, the ones after it is complete are not needed
    void push(const uint8_t* data, uint32_t total) {
        if (decoder_.full())
            return;
        auto coded = Container();
        for (auto end = data + uint64_t{frame_size_} * total; data != end; data += frame_size_)
            coded.push_back(Vector(data, data + frame_size_));
        decoder_.push(std::move(coded));
    }

    /// writes the data, the decoder keeps it
    int32_t pop(uint8_t* out, uint32_t cap) {
        if (size() < needed_)
            return ERROR_SHARES;
        // header
        auto length = frame_size_ - SEED_SIZE;
        auto total  = uint64_t{length} * needed_;
        if (total < HEADER_SIZE)
            return ERROR_STAMP;
        auto header = Vector();
        each(0, HEADER_SIZE, [&](auto part, auto count) { header.insert(header.end(), part, part + count); });
        auto magic = uint32_t{}, size = uint32_t{}, check = uint32_t{};
        auto it    = share::codec::helpers::copy(header.begin(), magic);
        it         = share::codec::helpers::copy(it, size);
        it         = share::codec::helpers::copy(it, check);
        if (magic != MAGIC || size > total - HEADER_SIZE)
            return ERROR_STAMP;
        // verify
        auto hash = checksum(nullptr, 0);
        each(HEADER_SIZE, size, [&](auto part, auto count) { hash = checksum(part, count, hash); });
        if (hash != check)
            return ERROR_STAMP;
        if (cap < size || (!out && size))
            return ERROR_BUFFER;
        each(HEADER_SIZE, size, [&](auto part, auto count) { out = std::copy(part, part + count, out); });
        return int32_t(size);
    }

  private:
    /// calls action(part, count) with the parts of the decoded frames in [from, from + size)
    template <typename Action>
    void each(uint32_t from, uint32_t size, Action action) {
        auto length = frame_size_ - SEED_SIZE;
        while (size) {
            auto count = std::min(size, length - from % length);
            action(decoder_.at(from / length).data() + from % length, count);
            from += count;
            size -= count;
        }
    }

    uint32_t needed_;
    uint32_t frame_size_;
    share::codec::decoder<Vector> decoder_;
};

bool valid_frame(uint32_t frame) { return frame > SEED_SIZE && (frame - SEED_SIZE) % sizeof(int) == 0; }
} // namespace

/// memory
EXPORT(cs_alloc) void* cs_alloc(uint32_t size) { return std::malloc(size ? size : 1); }
EXPORT(cs_free) void cs_free(void* ptr) { std::free(ptr); }

/// stamp size
EXPORT(cs_stamp_size) uint32_t cs_stamp_size() { return STAMP_SIZE; }

/// generate a stamp
/// @param type  token type (0 sparse, 1 stream, 2 message, 3 full)
/// @param seed
/// @param out   STAMP_SIZE bytes
/// @return STAMP_SIZE or error
EXPORT(cs_stamp) int32_t cs_stamp(uint32_t type, uint64_t seed, uint8_t* out) {
    if (type > uint32_t(share::codec::token::Type::FULL) || !out)
        return ERROR_ARGUMENT;
    auto stamp = share::codec::token::generate(share::codec::token::Type(type), seed);
    for (auto& density : *stamp) {
        *out++ = density.first;
        *out++ = density.second;
    }
    return STAMP_SIZE;
}

/// coded frame size
/// @param size  data size
/// @param needed number of frames needed to decode
/// @return frame size or error
EXPORT(cs_frame_size) int32_t cs_frame_size(uint32_t size, uint32_t needed) {
    if (needed == 0 || needed > MAX_NEEDED || size > (1u << 30))
        return ERROR_ARGUMENT;
    return int32_t(data_frame_size(size, needed) + SEED_SIZE);
}

/// encode data in coded frames
/// @param stamp STAMP_SIZE bytes
/// @param data
/// @param size
/// @param needed number of frames needed to decode (k)
/// @param total  number of coded frames (n >= k)
/// @param out   total * cs_frame_size(size, needed) bytes
/// @param cap   out capacity
/// @return frame size or error
EXPORT(cs_encode)
int32_t cs_encode(
  const uint8_t* stamp, const uint8_t* data, uint32_t size, uint32_t needed, uint32_t total,
  uint8_t* out, uint32_t cap) {
    auto frame_size = cs_frame_size(size, needed);
    if (frame_size < 0 || !stamp || (!data && size) || total < needed || total > MAX_FRAMES)
        return ERROR_ARGUMENT;
    auto token = load_stamp(stamp);
    if (!token)
        return ERROR_STAMP;

    return Encoder(data, size, needed, std::move(token)).pop(total, out, cap);
}

/// decode coded frames
/// @param stamp STAMP_SIZE bytes
/// @param data  total * frame bytes
/// @param frame coded frame size
/// @param total  number of coded frames
/// @param needed number of frames needed to decode (k)
/// @param out
/// @param cap   out capacity
/// @return data size or error
EXPORT(cs_decode)
int32_t cs_decode(
  const uint8_t* stamp, const uint8_t* data, uint32_t frame, uint32_t total, uint32_t needed,
  uint8_t* out, uint32_t cap) {
    if (!stamp || !data || needed == 0 || needed > MAX_NEEDED || total == 0 || total > MAX_FRAMES)
        return ERROR_ARGUMENT;
    if (!valid_frame(frame))
        return ERROR_ARGUMENT;
    if (total < needed)
        return ERROR_SHARES;
    auto token = load_stamp(stamp);
    if (!token)
        return ERROR_STAMP;

    auto decoder = Decoder(needed, frame, std::move(token));
    decoder.push(data, total);
    return decoder.pop(out, cap);
}

/// create an encoder
/// @param stamp STAMP_SIZE bytes
/// @param data  copied, it can be freed after
/// @param size
/// @param needed number of frames needed to decode (k)
/// @return encoder, to free with cs_encoder_free, or error
EXPORT(cs_encoder_new)
int32_t cs_encoder_new(const uint8_t* stamp, const uint8_t* data, uint32_t size, uint32_t needed) {
    if (cs_frame_size(size, needed) < 0 || !stamp || (!data && size))
        return ERROR_ARGUMENT;
    auto token = load_stamp(stamp);
    if (!token)
        return ERROR_STAMP;
    return int32_t(reinterpret_cast<intptr_t>(new Encoder(data, size, needed, std::move(token))));
}

/// next coded frames, different on every call
/// @param total number of frames (1 to 255), call again for more
/// @param out   total * cs_frame_size(size, needed) bytes
/// @param cap   out capacity
/// @return frame size or error
EXPORT(cs_encoder_pop)
int32_t cs_encoder_pop(Encoder* encoder, uint32_t total, uint8_t* out, uint32_t cap) {
    if (!encoder || total == 0 || total > MAX_FRAMES)
        return ERROR_ARGUMENT;
    return encoder->pop(total, out, cap);
}

EXPORT(cs_encoder_free) void cs_encoder_free(Encoder* encoder) { delete encoder; }

/// create a decoder
/// @param stamp STAMP_SIZE bytes
/// @param needed number of frames needed to decode (k)
/// @param frame coded frame size
/// @return decoder, to free with cs_decoder_free, or error
EXPORT(cs_decoder_new)
int32_t cs_decoder_new(const uint8_t* stamp, uint32_t needed, uint32_t frame) {
    if (!stamp || needed == 0 || needed > MAX_NEEDED || !valid_frame(frame))
        return ERROR_ARGUMENT;
    auto token = load_stamp(stamp);
    if (!token)
        return ERROR_STAMP;
    return int32_t(reinterpret_cast<intptr_t>(new Decoder(needed, frame, std::move(token))));
}

/// add coded frames
/// @param data  total * frame bytes
/// @param total number of frames (1 to 255)
/// @return independent frames so far, complete when it reaches needed, or error
EXPORT(cs_decoder_push)
int32_t cs_decoder_push(Decoder* decoder, const uint8_t* data, uint32_t total) {
    if (!decoder || !data || total == 0 || total > MAX_FRAMES)
        return ERROR_ARGUMENT;
    decoder->push(data, total);
    return int32_t(decoder->size());
}

/// @return independent frames so far
EXPORT(cs_decoder_size) int32_t cs_decoder_size(Decoder* decoder) {
    return decoder ? int32_t(decoder->size()) : ERROR_ARGUMENT;
}

/// decoded data
/// @param out
/// @param cap   out capacity, needed * frame is always enough
/// @return data size or error
EXPORT(cs_decoder_pop) int32_t cs_decoder_pop(Decoder* decoder, uint8_t* out, uint32_t cap) {
    return decoder ? decoder->pop(out, cap) : ERROR_ARGUMENT;
}

EXPORT(cs_decoder_free) void cs_decoder_free(Decoder* decoder) { delete decoder; }
