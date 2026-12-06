// Adapted from exoteric33/ps2-native-recomp f6d3068 (MIT). See THIRD_PARTY.md.
#pragma once
// Standalone raw deflate decoder (RFC 1951).
#include <cstddef>
#include <cstdint>

namespace ps2x::iop::disc_detail { class DiscFile; }

namespace ps2x::iop::chd_detail {

// Decodes the deflate stream (in, n) into out (capacity cap). Returns true and the number of bytes written in *produced when the
// stream ends properly; returns false with a plain reason in *error for damaged data or output that would not fit in cap. Never
// reads outside (in, n) or writes outside (out, cap), and never throws.
bool inflate_raw(const std::uint8_t *in, std::size_t n, std::uint8_t *out, std::size_t cap, std::size_t *produced, const char **error);

// Stream a CISO block from a bounded file range. Stops at the end of the deflate stream.
std::size_t inflate_file(disc_detail::DiscFile &file, std::uint64_t offset, std::uint64_t length,
                         std::uint8_t *out, std::size_t capacity);

}  // namespace ps2x::iop::chd_detail
