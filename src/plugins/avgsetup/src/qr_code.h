/* SPDX-License-Identifier: GPL-2.0-only
 * Minimal ISO/IEC 18004 QR Code encoder (Byte mode, ECC Level M, Versions 1..6).
 * Zero external dependencies; renders scannable QR codes directly onto VDR cPixmap.
 */
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace avgsetup {

struct QrMatrix {
    int size = 0;
    std::vector<uint8_t> modules; // 1 = dark, 0 = light (row-major: y * size + x)

    bool Get(int x, int y) const
    {
        if (x < 0 || y < 0 || x >= size || y >= size) return false;
        return modules[static_cast<size_t>(y * size + x)] != 0;
    }
};

// Encodes UTF-8/ASCII payload (up to 106 bytes) into a QR matrix (ECC Level M).
// Returns empty QrMatrix (size == 0) if payload is empty or too long.
QrMatrix EncodeQrCode(const std::string &payload);

} // namespace avgsetup
