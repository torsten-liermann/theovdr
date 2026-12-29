/* SPDX-License-Identifier: GPL-2.0-only
 * Minimal ISO/IEC 18004 QR Code encoder (Byte mode, ECC Level M, Versions 1..6).
 */
#include "qr_code.h"

#include <algorithm>
#include <array>
#include <climits>

namespace avgsetup {

namespace {

struct VersionSpec {
    int version;
    int size;
    int totalCodewords;
    int dataCodewords;
    int numBlocks;
    int ecPerBlock;
    int alignCenter; // 0 for v1
    int remainderBits;
};

constexpr VersionSpec kSpecs[6] = {
    {1, 21,  26,  16, 1, 10,  0, 0},
    {2, 25,  44,  28, 1, 16, 18, 7},
    {3, 29,  70,  44, 1, 26, 22, 7},
    {4, 33, 100,  64, 2, 18, 26, 7},
    {5, 37, 134,  86, 2, 24, 30, 7},
    {6, 41, 172, 108, 4, 16, 34, 7},
};

uint8_t GfMul(uint8_t a, uint8_t b)
{
    uint8_t p = 0;
    for (int i = 0; i < 8; i++) {
        if (b & 1) p ^= a;
        bool hi = (a & 0x80) != 0;
        a <<= 1;
        if (hi) a ^= 0x1D; // x^8 + x^4 + x^3 + x^2 + 1 (0x11D)
        b >>= 1;
    }
    return p;
}

std::vector<uint8_t> RsGenerator(int degree)
{
    std::vector<uint8_t> g(static_cast<size_t>(degree + 1), 0);
    g[0] = 1;
    uint8_t root = 1;
    for (int i = 0; i < degree; i++) {
        for (int j = i + 1; j >= 1; j--) {
            g[static_cast<size_t>(j)] ^= GfMul(g[static_cast<size_t>(j - 1)], root);
        }
        root = GfMul(root, 2);
    }
    return g; // g[0]=1 (highest x^degree), g[degree]=const
}

std::vector<uint8_t> RsRemainder(const uint8_t *data, size_t len, int ecLen)
{
    auto gen = RsGenerator(ecLen);
    std::vector<uint8_t> rem(static_cast<size_t>(ecLen), 0);
    for (size_t i = 0; i < len; i++) {
        uint8_t factor = data[i] ^ rem[0];
        for (int j = 0; j < ecLen - 1; j++) {
            rem[static_cast<size_t>(j)] = rem[static_cast<size_t>(j + 1)] ^ GfMul(gen[static_cast<size_t>(j + 1)], factor);
        }
        rem[static_cast<size_t>(ecLen - 1)] = GfMul(gen[static_cast<size_t>(ecLen)], factor);
    }
    return rem;
}

void AppendBits(std::vector<uint8_t> &bits, uint32_t val, int count)
{
    for (int i = count - 1; i >= 0; i--) {
        bits.push_back(static_cast<uint8_t>((val >> i) & 1U));
    }
}

bool ApplyMaskCondition(int mask, int r, int c)
{
    switch (mask) {
        case 0: return ((r + c) % 2) == 0;
        case 1: return (r % 2) == 0;
        case 2: return (c % 3) == 0;
        case 3: return ((r + c) % 3) == 0;
        case 4: return (((r / 2) + (c / 3)) % 2) == 0;
        case 5: return ((r * c) % 2) + ((r * c) % 3) == 0;
        case 6: return ((((r * c) % 2) + ((r * c) % 3)) % 2) == 0;
        case 7: return ((((r + c) % 2) + ((r * c) % 3)) % 2) == 0;
        default: return false;
    }
}

uint32_t FormatInfoBits(int mask)
{
    // ECC Level M = 00, mask = 3 bits -> 5-bit data
    uint32_t data = static_cast<uint32_t>(mask & 7);
    uint32_t rem = data << 10;
    for (int i = 14; i >= 10; i--) {
        if ((rem >> i) & 1U) {
            rem ^= (0x537U << (i - 10));
        }
    }
    return ((data << 10) | rem) ^ 0x5412U;
}

void WriteFormatBits(std::vector<uint8_t> &m, int size, int mask)
{
    uint32_t bits = FormatInfoBits(mask);
    auto setBit = [&](int x, int y, int idx) {
        m[static_cast<size_t>(y * size + x)] = static_cast<uint8_t>((bits >> idx) & 1U);
    };
    // Around top-left finder
    for (int i = 0; i <= 5; i++) setBit(8, i, i);
    setBit(8, 7, 6);
    setBit(8, 8, 7);
    setBit(7, 8, 8);
    for (int i = 9; i < 15; i++) setBit(14 - i, 8, i);
    // Split across bottom-left and top-right
    for (int i = 0; i < 8; i++) setBit(size - 1 - i, 8, i);
    for (int i = 8; i < 15; i++) setBit(8, size - 15 + i, i);
    // Fixed dark module
    m[static_cast<size_t>((size - 8) * size + 8)] = 1;
}

int PenaltyScore(const std::vector<uint8_t> &m, int size)
{
    int score = 0;
    auto at = [&](int x, int y) -> uint8_t { return m[static_cast<size_t>(y * size + x)]; };

    // Rule 1: 5+ consecutive same color in row/col
    for (int y = 0; y < size; y++) {
        int run = 1;
        for (int x = 1; x < size; x++) {
            if (at(x, y) == at(x - 1, y)) {
                run++;
                if (run == 5) score += 3;
                else if (run > 5) score += 1;
            } else {
                run = 1;
            }
        }
    }
    for (int x = 0; x < size; x++) {
        int run = 1;
        for (int y = 1; y < size; y++) {
            if (at(x, y) == at(x, y - 1)) {
                run++;
                if (run == 5) score += 3;
                else if (run > 5) score += 1;
            } else {
                run = 1;
            }
        }
    }

    // Rule 2: 2x2 blocks
    for (int y = 0; y < size - 1; y++) {
        for (int x = 0; x < size - 1; x++) {
            uint8_t c = at(x, y);
            if (c == at(x + 1, y) && c == at(x, y + 1) && c == at(x + 1, y + 1))
                score += 3;
        }
    }

    // Rule 3: finder-like patterns 10111010000 or 00001011101
    static constexpr uint8_t p1[11] = {1, 0, 1, 1, 1, 0, 1, 0, 0, 0, 0};
    static constexpr uint8_t p2[11] = {0, 0, 0, 0, 1, 0, 1, 1, 1, 0, 1};
    for (int y = 0; y < size; y++) {
        for (int x = 0; x <= size - 11; x++) {
            bool m1 = true, m2 = true;
            for (int k = 0; k < 11; k++) {
                if (at(x + k, y) != p1[k]) m1 = false;
                if (at(x + k, y) != p2[k]) m2 = false;
            }
            if (m1 || m2) score += 40;
        }
    }
    for (int x = 0; x < size; x++) {
        for (int y = 0; y <= size - 11; y++) {
            bool m1 = true, m2 = true;
            for (int k = 0; k < 11; k++) {
                if (at(x, y + k) != p1[k]) m1 = false;
                if (at(x, y + k) != p2[k]) m2 = false;
            }
            if (m1 || m2) score += 40;
        }
    }

    // Rule 4: balance of dark modules
    int dark = 0;
    for (uint8_t v : m) dark += (v != 0);
    int total = size * size;
    int k = std::abs(dark * 20 - total * 10) / total;
    score += k * 10;
    return score;
}

} // namespace

QrMatrix EncodeQrCode(const std::string &payload)
{
    QrMatrix result;
    if (payload.empty()) return result;

    const VersionSpec *spec = nullptr;
    for (const auto &s : kSpecs) {
        // Byte mode: 4-bit mode + 8-bit length + 8*N bits <= dataCodewords * 8
        int maxBytes = s.dataCodewords - 2;
        if (static_cast<int>(payload.size()) <= maxBytes) {
            spec = &s;
            break;
        }
    }
    if (!spec) return result;

    // 1. Encode data bits (Byte mode = 0100)
    std::vector<uint8_t> bits;
    bits.reserve(static_cast<size_t>(spec->dataCodewords * 8));
    AppendBits(bits, 0x4U, 4);
    AppendBits(bits, static_cast<uint32_t>(payload.size()), 8);
    for (unsigned char ch : payload) {
        AppendBits(bits, ch, 8);
    }
    int totalDataBits = spec->dataCodewords * 8;
    int term = std::min(4, totalDataBits - static_cast<int>(bits.size()));
    AppendBits(bits, 0, term);
    while ((bits.size() % 8) != 0) bits.push_back(0);

    std::vector<uint8_t> dataCw;
    dataCw.reserve(static_cast<size_t>(spec->dataCodewords));
    for (size_t i = 0; i < bits.size(); i += 8) {
        uint8_t b = 0;
        for (int j = 0; j < 8; j++) b = static_cast<uint8_t>((b << 1) | bits[i + static_cast<size_t>(j)]);
        dataCw.push_back(b);
    }
    static constexpr uint8_t kPad[2] = {0xEC, 0x11};
    int padIdx = 0;
    while (static_cast<int>(dataCw.size()) < spec->dataCodewords) {
        dataCw.push_back(kPad[padIdx & 1]);
        padIdx++;
    }

    // 2. Reed-Solomon ECC & interleaving across blocks
    int blockDataLen = spec->dataCodewords / spec->numBlocks;
    std::vector<std::vector<uint8_t>> ecBlocks;
    ecBlocks.reserve(static_cast<size_t>(spec->numBlocks));
    for (int b = 0; b < spec->numBlocks; b++) {
        ecBlocks.push_back(RsRemainder(dataCw.data() + b * blockDataLen,
                                       static_cast<size_t>(blockDataLen),
                                       spec->ecPerBlock));
    }

    std::vector<uint8_t> codewords;
    codewords.reserve(static_cast<size_t>(spec->totalCodewords));
    for (int i = 0; i < blockDataLen; i++) {
        for (int b = 0; b < spec->numBlocks; b++) {
            codewords.push_back(dataCw[static_cast<size_t>(b * blockDataLen + i)]);
        }
    }
    for (int i = 0; i < spec->ecPerBlock; i++) {
        for (int b = 0; b < spec->numBlocks; b++) {
            codewords.push_back(ecBlocks[static_cast<size_t>(b)][static_cast<size_t>(i)]);
        }
    }

    std::vector<uint8_t> stream;
    stream.reserve(codewords.size() * 8 + static_cast<size_t>(spec->remainderBits));
    for (uint8_t cw : codewords) AppendBits(stream, cw, 8);
    AppendBits(stream, 0, spec->remainderBits);

    // 3. Function patterns
    int size = spec->size;
    std::vector<uint8_t> base(static_cast<size_t>(size * size), 0);
    std::vector<uint8_t> isFunc(static_cast<size_t>(size * size), 0);

    auto setFunc = [&](int x, int y, uint8_t dark) {
        if (x < 0 || y < 0 || x >= size || y >= size) return;
        base[static_cast<size_t>(y * size + x)] = dark;
        isFunc[static_cast<size_t>(y * size + x)] = 1;
    };

    auto drawFinder = [&](int cx, int cy) {
        for (int dy = -4; dy <= 4; dy++) {
            for (int dx = -4; dx <= 4; dx++) {
                int dist = std::max(std::abs(dx), std::abs(dy));
                uint8_t dark = (dist != 2 && dist != 4) ? 1 : 0;
                setFunc(cx + dx, cy + dy, dark);
            }
        }
    };
    drawFinder(3, 3);
    drawFinder(size - 4, 3);
    drawFinder(3, size - 4);

    // Timing patterns
    for (int i = 0; i < size; i++) {
        if (!isFunc[static_cast<size_t>(6 * size + i)]) setFunc(i, 6, (i % 2 == 0) ? 1 : 0);
        if (!isFunc[static_cast<size_t>(i * size + 6)]) setFunc(6, i, (i % 2 == 0) ? 1 : 0);
    }

    // Alignment pattern (Versions 2..6 have single bottom-right center at alignCenter)
    if (spec->alignCenter > 0) {
        int ac = spec->alignCenter;
        for (int dy = -2; dy <= 2; dy++) {
            for (int dx = -2; dx <= 2; dx++) {
                int dist = std::max(std::abs(dx), std::abs(dy));
                setFunc(ac + dx, ac + dy, (dist != 1) ? 1 : 0);
            }
        }
    }

    // Reserve format info + dark module
    for (int i = 0; i <= 8; i++) {
        if (!isFunc[static_cast<size_t>(8 * size + i)]) setFunc(i, 8, 0);
        if (!isFunc[static_cast<size_t>(i * size + 8)]) setFunc(8, i, 0);
    }
    for (int i = 0; i < 8; i++) {
        setFunc(size - 1 - i, 8, 0);
        setFunc(8, size - 1 - i, 0);
    }
    setFunc(8, size - 8, 1);

    // 4. Zigzag data placement
    size_t bitIdx = 0;
    for (int right = size - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        bool upward = (((right + 1) / 2) & 1) == ((size / 2) & 1);
        for (int vert = 0; vert < size; vert++) {
            int y = upward ? (size - 1 - vert) : vert;
            for (int j = 0; j < 2; j++) {
                int x = right - j;
                size_t idx = static_cast<size_t>(y * size + x);
                if (!isFunc[idx]) {
                    base[idx] = (bitIdx < stream.size()) ? stream[bitIdx++] : 0;
                }
            }
        }
    }

    // 5. Evaluate masks 0..7 and choose lowest penalty
    int bestScore = INT_MAX;
    std::vector<uint8_t> bestMat;
    for (int mask = 0; mask < 8; mask++) {
        auto cand = base;
        for (int y = 0; y < size; y++) {
            for (int x = 0; x < size; x++) {
                size_t idx = static_cast<size_t>(y * size + x);
                if (!isFunc[idx] && ApplyMaskCondition(mask, y, x)) {
                    cand[idx] ^= 1U;
                }
            }
        }
        WriteFormatBits(cand, size, mask);
        int sc = PenaltyScore(cand, size);
        if (sc < bestScore) {
            bestScore = sc;
            bestMat = std::move(cand);
        }
    }

    result.size = size;
    result.modules = std::move(bestMat);
    return result;
}

} // namespace avgsetup
