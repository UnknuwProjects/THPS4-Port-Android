#pragma once

#include <cstdint>
#include <cstring>
#include <string>

// The game's name checksum: reflected CRC32, init 0xFFFFFFFF, NO final
// XOR - equivalently zlib.crc32(folded) ^ 0xFFFFFFFF - over the name
// folded to lower case with '/' mapped to '\\'. Verified against the
// game's own pairs (hawk = 0xD32209F9, PortSettingIs = 0xEF94AAB1).
inline uint32_t QbKey(const char* name, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        if (c == '/') c = '\\';
        crc ^= c;
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return crc;
}

inline uint32_t QbKey(const char* name) { return QbKey(name, std::strlen(name)); }

inline uint32_t QbKey(const std::string& name) { return QbKey(name.data(), name.size()); }
