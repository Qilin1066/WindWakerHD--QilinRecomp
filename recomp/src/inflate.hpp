// zlib streams (RFC 1950) holding DEFLATE data (RFC 1951): how an RPX stores
// its sections. Our own decoder, written from the two RFCs: it is small, and
// it keeps the tools free of a dependency. Runtime code: no std::format.
//
// Strict: the output must be exactly `expected_size` bytes, the Adler-32 must
// match, and nothing may follow the stream. Anything else is an error message,
// never a partial result.
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <vector>

namespace qilin {

std::expected<std::vector<uint8_t>, std::string> zlib_inflate(std::span<const uint8_t> in, size_t expected_size);

uint32_t adler32(std::span<const uint8_t> data);

}  // namespace qilin
