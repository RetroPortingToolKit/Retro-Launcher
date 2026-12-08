#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace retcomm {

namespace fs = std::filesystem;

// Lowercase hex without 0x prefix. Empty string on I/O error.
// skip_bytes: ignore a leading header (e.g. 512-byte SNES SMC) before hashing.
std::string file_crc32_hex(const fs::path& path, std::uint64_t skip_bytes = 0);
std::string file_md5_hex(const fs::path& path, std::uint64_t skip_bytes = 0);
std::string file_sha1_hex(const fs::path& path, std::uint64_t skip_bytes = 0);
std::string file_sha256_hex(const fs::path& path, std::uint64_t skip_bytes = 0);

std::string crc32_hex(uint32_t crc);
std::string to_lower_hex(const std::string& s);

// In-memory digests, lowercase hex. HMAC per RFC 2104 (64-byte block).
std::string sha256_hex(const std::string& data);
std::string hmac_sha256_hex(const std::string& key, const std::string& msg);

// CRC32, MD5, SHA-1 and SHA-256 of one byte stream in a single pass, in the
// same lowercase hex as the file_*_hex functions. For data that is not a plain
// file (a disc track decoded out of a CHD).
class MultiDigest {
public:
    MultiDigest();
    ~MultiDigest();
    MultiDigest(const MultiDigest&) = delete;
    MultiDigest& operator=(const MultiDigest&) = delete;
    void update(const void* data, std::size_t len);
    void finish(std::string& crc32, std::string& md5, std::string& sha1, std::string& sha256);

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace retcomm
