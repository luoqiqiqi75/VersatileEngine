// ----------------------------------------------------------------------------
// ve/cpp/src/core/impl/gzip.h — Self-contained RFC 1952 GZIP / RFC 1951 DEFLATE
// ----------------------------------------------------------------------------
// Zero external dependencies, portable C++17, exception-free.
//   - gzipDecompress : Full RFC 1951 INFLATE (Stored + Fixed + Dynamic Huffman)
//                      + RFC 1952 GZIP header & CRC32/ISIZE verification.
//                      Compatible with Python gzip, Node/Browser zlib, gzip CLI.
//   - gzipCompress   : Fast LZ77 (32 KB window, hash chains) + Fixed Huffman
//                      wrapped in standard RFC 1952 GZIP container.
// ----------------------------------------------------------------------------
#pragma once

#include "ve/core/var.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace ve::impl::gzip {

inline bool isGzip(const uint8_t* data, std::size_t size) noexcept
{
    return data && size >= 18 && data[0] == 0x1Fu && data[1] == 0x8Bu && data[2] == 0x08u;
}

inline uint32_t crc32Update(uint32_t crc, const uint8_t* buf, std::size_t len) noexcept
{
    static const std::array<uint32_t, 256> table = []() {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            t[i] = c;
        }
        return t;
    }();
    uint32_t c = crc ^ 0xFFFFFFFFu;
    for (std::size_t i = 0; i < len; ++i) {
        c = table[(c ^ buf[i]) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

namespace detail {

constexpr uint16_t LEN_BASE[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};
constexpr uint8_t LEN_EXTRA[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};
constexpr uint16_t DIST_BASE[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
};
constexpr uint8_t DIST_EXTRA[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};
constexpr uint8_t CL_ORDER[19] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

struct BitReader {
    const uint8_t* data;
    std::size_t    size;
    std::size_t    pos = 0;
    uint64_t       bit_buf = 0;
    int            bit_cnt = 0;

    bool ensure(int n) noexcept
    {
        while (bit_cnt < n) {
            if (pos >= size) return false;
            bit_buf |= static_cast<uint64_t>(data[pos++]) << bit_cnt;
            bit_cnt += 8;
        }
        return true;
    }

    bool readBits(int n, uint32_t& out) noexcept
    {
        if (n == 0) {
            out = 0;
            return true;
        }
        if (!ensure(n)) return false;
        out = static_cast<uint32_t>(bit_buf & ((uint64_t(1) << n) - 1u));
        bit_buf >>= n;
        bit_cnt -= n;
        return true;
    }

    void alignByte() noexcept
    {
        const int drop = bit_cnt & 7;
        bit_buf >>= drop;
        bit_cnt -= drop;
    }

    std::size_t bytePos() const noexcept
    {
        return pos - static_cast<std::size_t>(bit_cnt >> 3);
    }
};

struct HuffTable {
    static constexpr int FAST_BITS = 9;
    static constexpr int MAX_BITS  = 15;
    // Fast 9-bit lookup: low 12 bits = symbol, high 4 bits = code length (0 = slow path / invalid)
    uint16_t fast[1 << FAST_BITS]{};
    uint16_t count[MAX_BITS + 1]{};
    uint16_t symbols[320]{};
    int      max_len = 0;

    bool build(const uint8_t* lengths, int num_syms) noexcept
    {
        std::memset(fast, 0, sizeof(fast));
        std::memset(count, 0, sizeof(count));
        max_len = 0;
        for (int i = 0; i < num_syms; ++i) {
            const uint8_t l = lengths[i];
            if (l > MAX_BITS) return false;
            if (l > 0) {
                ++count[l];
                if (l > max_len) max_len = l;
            }
        }
        if (max_len == 0) return true;

        // Check oversubscribed tree
        int left = 1;
        for (int l = 1; l <= MAX_BITS; ++l) {
            left <<= 1;
            left -= count[l];
            if (left < 0) return false;
        }

        uint16_t offsets[MAX_BITS + 1]{};
        uint16_t code = 0;
        uint16_t first_code[MAX_BITS + 1]{};
        for (int l = 1; l <= MAX_BITS; ++l) {
            offsets[l] = offsets[l - 1] + count[l - 1];
            code = static_cast<uint16_t>((code + count[l - 1]) << 1);
            first_code[l] = code;
        }

        uint16_t next_code[MAX_BITS + 1];
        std::memcpy(next_code, first_code, sizeof(first_code));

        for (int sym = 0; sym < num_syms; ++sym) {
            const uint8_t l = lengths[sym];
            if (l == 0) continue;
            symbols[offsets[l]++] = static_cast<uint16_t>(sym);
            const uint16_t c = next_code[l]++;
            if (l <= FAST_BITS) {
                // Reverse l bits for LSB-first fast table indexing
                uint16_t rev = 0;
                for (int b = 0; b < l; ++b) {
                    rev = static_cast<uint16_t>((rev << 1) | ((c >> b) & 1u));
                }
                const uint16_t entry = static_cast<uint16_t>((l << 12) | sym);
                const int step = 1 << l;
                for (int idx = rev; idx < (1 << FAST_BITS); idx += step) {
                    fast[idx] = entry;
                }
            }
        }
        return true;
    }

    bool decode(BitReader& br, uint16_t& out_sym) const noexcept
    {
        if (max_len == 0) return false;
        // Refill up to max_len bits when available
        while (br.bit_cnt < max_len && br.pos < br.size) {
            br.bit_buf |= static_cast<uint64_t>(br.data[br.pos++]) << br.bit_cnt;
            br.bit_cnt += 8;
        }
        const uint16_t f = fast[br.bit_buf & ((1u << FAST_BITS) - 1u)];
        if (f != 0) {
            const int len = f >> 12;
            if (br.bit_cnt < len) return false;
            br.bit_buf >>= len;
            br.bit_cnt -= len;
            out_sym = static_cast<uint16_t>(f & 0x0FFFu);
            return true;
        }
        // Slow path (> 9 bits)
        uint32_t code = 0;
        uint32_t first = 0;
        uint32_t index = 0;
        for (int len = 1; len <= max_len; ++len) {
            if (br.bit_cnt < len) return false;
            code = (code << 1) | static_cast<uint32_t>((br.bit_buf >> (len - 1)) & 1u);
            const uint32_t cnt = count[len];
            if (code - first < cnt) {
                br.bit_buf >>= len;
                br.bit_cnt -= len;
                out_sym = symbols[index + (code - first)];
                return true;
            }
            index += cnt;
            first = (first + cnt) << 1;
        }
        return false;
    }
};

struct BitWriter {
    Bytes    out;
    uint64_t bit_buf = 0;
    int      bit_cnt = 0;

    void writeBits(uint32_t val, int n)
    {
        bit_buf |= (static_cast<uint64_t>(val) & ((uint64_t(1) << n) - 1u)) << bit_cnt;
        bit_cnt += n;
        while (bit_cnt >= 8) {
            out.push_back(static_cast<uint8_t>(bit_buf & 0xFFu));
            bit_buf >>= 8;
            bit_cnt -= 8;
        }
    }

    void writeHuffMSB(uint32_t code, int n)
    {
        uint32_t rev = 0;
        for (int i = 0; i < n; ++i) {
            rev = (rev << 1) | ((code >> i) & 1u);
        }
        writeBits(rev, n);
    }

    void flushByteAlign()
    {
        if (bit_cnt > 0) {
            out.push_back(static_cast<uint8_t>(bit_buf & 0xFFu));
            bit_buf = 0;
            bit_cnt = 0;
        }
    }

    void writeU32LE(uint32_t v)
    {
        flushByteAlign();
        out.push_back(static_cast<uint8_t>(v & 0xFFu));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
        out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    }
};

inline void emitFixedLitLen(BitWriter& bw, uint16_t sym)
{
    if (sym <= 143) bw.writeHuffMSB(0x30u + sym, 8);
    else if (sym <= 255) bw.writeHuffMSB(0x190u + (sym - 144), 9);
    else if (sym <= 279) bw.writeHuffMSB(sym - 256, 7);
    else bw.writeHuffMSB(0xC0u + (sym - 280), 8);
}

inline void findLenCode(uint32_t len, uint16_t& sym, uint8_t& extra_bits, uint32_t& extra_val) noexcept
{
    if (len == 258) {
        sym = 285;
        extra_bits = 0;
        extra_val = 0;
        return;
    }
    for (int i = 27; i >= 0; --i) {
        if (len >= LEN_BASE[i]) {
            sym = static_cast<uint16_t>(257 + i);
            extra_bits = LEN_EXTRA[i];
            extra_val = len - LEN_BASE[i];
            return;
        }
    }
}

inline void findDistCode(uint32_t dist, uint16_t& sym, uint8_t& extra_bits, uint32_t& extra_val) noexcept
{
    for (int i = 29; i >= 0; --i) {
        if (dist >= DIST_BASE[i]) {
            sym = static_cast<uint16_t>(i);
            extra_bits = DIST_EXTRA[i];
            extra_val = dist - DIST_BASE[i];
            return;
        }
    }
}

} // namespace detail

inline bool gzipDecompress(const uint8_t* src, std::size_t len, Bytes& out)
{
    out.clear();
    if (!isGzip(src, len)) return false;

    const uint8_t flg = src[3];
    if ((flg & 0xE0u) != 0) return false; // reserved GZIP flags must be 0

    std::size_t pos = 10;
    if (flg & 0x04u) { // FEXTRA
        if (pos + 2 > len) return false;
        const uint16_t xlen = static_cast<uint16_t>(src[pos] | (src[pos + 1] << 8));
        pos += 2;
        if (pos + xlen > len) return false;
        pos += xlen;
    }
    if (flg & 0x08u) { // FNAME
        while (pos < len && src[pos] != 0) ++pos;
        if (pos >= len) return false;
        ++pos;
    }
    if (flg & 0x10u) { // FCOMMENT
        while (pos < len && src[pos] != 0) ++pos;
        if (pos >= len) return false;
        ++pos;
    }
    if (flg & 0x02u) { // FHCRC
        if (pos + 2 > len) return false;
        pos += 2;
    }
    if (pos + 8 > len) return false;

    // Pre-reserve using trailer ISIZE hint (capped safely to avoid zip-bomb OOM on corrupt headers)
    uint32_t hint_isize = 0;
    std::memcpy(&hint_isize, src + len - 4, 4);
    if (hint_isize > 0 && hint_isize <= 256u * 1024u * 1024u) {
        out.reserve(hint_isize);
    }

    detail::BitReader br{src + pos, len - pos - 8};
    detail::HuffTable fixed_lit, fixed_dist;
    bool fixed_ready = false;

    uint32_t bfinal = 0;
    while (!bfinal) {
        uint32_t btype = 0;
        if (!br.readBits(1, bfinal) || !br.readBits(2, btype)) return false;

        if (btype == 0) {
            br.alignByte();
            uint32_t blen = 0, nlen = 0;
            if (!br.readBits(16, blen) || !br.readBits(16, nlen)) return false;
            if ((blen ^ 0xFFFFu) != nlen) return false;
            const std::size_t cur_byte = br.bytePos();
            if (cur_byte + blen > br.size) return false;
            // Drain buffered bytes first or reset reader cleanly to cur_byte
            br.pos = cur_byte + blen;
            br.bit_buf = 0;
            br.bit_cnt = 0;
            const std::size_t old_sz = out.size();
            out.resize(old_sz + blen);
            if (blen > 0) std::memcpy(out.data() + old_sz, br.data + cur_byte, blen);
            continue;
        }

        detail::HuffTable dyn_lit, dyn_dist;
        const detail::HuffTable* lit_tab = nullptr;
        const detail::HuffTable* dist_tab = nullptr;

        if (btype == 1) {
            if (!fixed_ready) {
                uint8_t ll[288], dl[32];
                for (int i = 0; i <= 143; ++i) ll[i] = 8;
                for (int i = 144; i <= 255; ++i) ll[i] = 9;
                for (int i = 256; i <= 279; ++i) ll[i] = 7;
                for (int i = 280; i <= 287; ++i) ll[i] = 8;
                for (int i = 0; i < 32; ++i) dl[i] = 5;
                fixed_lit.build(ll, 288);
                fixed_dist.build(dl, 32);
                fixed_ready = true;
            }
            lit_tab = &fixed_lit;
            dist_tab = &fixed_dist;
        } else if (btype == 2) {
            uint32_t hlit = 0, hdist = 0, hclen = 0;
            if (!br.readBits(5, hlit) || !br.readBits(5, hdist) || !br.readBits(4, hclen))
                return false;
            hlit += 257;
            hdist += 1;
            hclen += 4;
            if (hlit > 286 || hdist > 30) return false;

            uint8_t cl_lens[19]{};
            for (uint32_t i = 0; i < hclen; ++i) {
                uint32_t v = 0;
                if (!br.readBits(3, v)) return false;
                cl_lens[detail::CL_ORDER[i]] = static_cast<uint8_t>(v);
            }
            detail::HuffTable cl_tab;
            if (!cl_tab.build(cl_lens, 19)) return false;

            uint8_t lens[320]{};
            const uint32_t total = hlit + hdist;
            uint32_t idx = 0;
            while (idx < total) {
                uint16_t sym = 0;
                if (!cl_tab.decode(br, sym)) return false;
                if (sym <= 15) {
                    lens[idx++] = static_cast<uint8_t>(sym);
                } else if (sym == 16) {
                    if (idx == 0) return false;
                    uint32_t rep = 0;
                    if (!br.readBits(2, rep)) return false;
                    rep += 3;
                    if (idx + rep > total) return false;
                    const uint8_t prev = lens[idx - 1];
                    for (uint32_t k = 0; k < rep; ++k) lens[idx++] = prev;
                } else if (sym == 17) {
                    uint32_t rep = 0;
                    if (!br.readBits(3, rep)) return false;
                    rep += 3;
                    if (idx + rep > total) return false;
                    for (uint32_t k = 0; k < rep; ++k) lens[idx++] = 0;
                } else if (sym == 18) {
                    uint32_t rep = 0;
                    if (!br.readBits(7, rep)) return false;
                    rep += 11;
                    if (idx + rep > total) return false;
                    for (uint32_t k = 0; k < rep; ++k) lens[idx++] = 0;
                } else {
                    return false;
                }
            }
            if (lens[256] == 0) return false; // end-of-block must exist
            if (!dyn_lit.build(lens, static_cast<int>(hlit))) return false;
            if (!dyn_dist.build(lens + hlit, static_cast<int>(hdist))) return false;
            lit_tab = &dyn_lit;
            dist_tab = &dyn_dist;
        } else {
            return false;
        }

        while (true) {
            uint16_t sym = 0;
            if (!lit_tab->decode(br, sym)) return false;
            if (sym < 256) {
                out.push_back(static_cast<uint8_t>(sym));
            } else if (sym == 256) {
                break;
            } else {
                const uint32_t l_idx = sym - 257u;
                if (l_idx >= 29) return false;
                uint32_t extra = 0;
                if (!br.readBits(detail::LEN_EXTRA[l_idx], extra)) return false;
                const uint32_t match_len = detail::LEN_BASE[l_idx] + extra;

                uint16_t d_sym = 0;
                if (!dist_tab->decode(br, d_sym) || d_sym >= 30) return false;
                uint32_t d_extra = 0;
                if (!br.readBits(detail::DIST_EXTRA[d_sym], d_extra)) return false;
                const uint32_t match_dist = detail::DIST_BASE[d_sym] + d_extra;

                if (match_dist == 0 || match_dist > out.size()) return false;
                const std::size_t start_off = out.size() - match_dist;
                const std::size_t old_sz = out.size();
                out.resize(old_sz + match_len);
                uint8_t* dst = out.data();
                if (match_dist >= match_len) {
                    std::memcpy(dst + old_sz, dst + start_off, match_len);
                } else {
                    for (uint32_t k = 0; k < match_len; ++k) {
                        dst[old_sz + k] = dst[start_off + k];
                    }
                }
            }
        }
    }

    // Verify RFC 1952 trailer (CRC32 + ISIZE mod 2^32)
    uint32_t expected_crc = 0, expected_isize = 0;
    std::memcpy(&expected_crc, src + len - 8, 4);
    std::memcpy(&expected_isize, src + len - 4, 4);
    const uint32_t actual_crc = crc32Update(0, out.data(), out.size());
    const uint32_t actual_isize = static_cast<uint32_t>(out.size() & 0xFFFFFFFFu);
    if (actual_crc != expected_crc || actual_isize != expected_isize) {
        out.clear();
        return false;
    }
    return true;
}

inline Bytes gzipCompress(const uint8_t* src, std::size_t len)
{
    detail::BitWriter bw;
    bw.out.reserve(len / 2 + 64);

    // 10-byte RFC 1952 GZIP header
    const uint8_t hdr[10] = {0x1Fu, 0x8Bu, 0x08u, 0x00u, 0, 0, 0, 0, 0x00u, 0xFFu};
    bw.out.insert(bw.out.end(), hdr, hdr + 10);

    // Single BFINAL=1, BTYPE=01 (Fixed Huffman) DEFLATE block
    bw.writeBits(1, 1); // BFINAL = 1
    bw.writeBits(1, 2); // BTYPE = 01 (Fixed Huffman)

    constexpr uint32_t HASH_BITS = 15;
    constexpr uint32_t HASH_SIZE = 1u << HASH_BITS;
    constexpr uint32_t HASH_MASK = HASH_SIZE - 1u;
    constexpr uint32_t WIN_SIZE  = 32768u;
    constexpr uint32_t WIN_MASK  = WIN_SIZE - 1u;

    std::vector<int32_t> head(HASH_SIZE, -1);
    std::vector<int32_t> prev(WIN_SIZE, -1);

    auto hash4 = [&](std::size_t p) noexcept -> uint32_t {
        uint32_t v = 0;
        std::memcpy(&v, src + p, 4);
        return (v * 0x1E35A7BDu) >> (32 - HASH_BITS);
    };

    std::size_t i = 0;
    while (i < len) {
        uint32_t best_len = 0;
        uint32_t best_dist = 0;

        if (i + 4 <= len) {
            const uint32_t h = hash4(i);
            int32_t cand = head[h];
            prev[i & WIN_MASK] = cand;
            head[h] = static_cast<int32_t>(i);

            int chain = 0;
            const uint32_t max_len = static_cast<uint32_t>(
                (len - i) < 258 ? (len - i) : 258
            );
            while (cand >= 0 && chain < 32) {
                const std::size_t cpos = static_cast<std::size_t>(cand);
                const std::size_t dist = i - cpos;
                if (dist > WIN_SIZE) break;
                if (src[cpos + best_len] == src[i + best_len] &&
                    std::memcmp(src + cpos, src + i, 4) == 0) {
                    uint32_t mlen = 4;
                    while (mlen < max_len && src[cpos + mlen] == src[i + mlen]) {
                        ++mlen;
                    }
                    if (mlen > best_len) {
                        best_len = mlen;
                        best_dist = static_cast<uint32_t>(dist);
                        if (mlen == max_len) break;
                    }
                }
                cand = prev[cpos & WIN_MASK];
                ++chain;
            }
        }

        if (best_len >= 4) {
            uint16_t l_sym = 0, d_sym = 0;
            uint8_t l_eb = 0, d_eb = 0;
            uint32_t l_ev = 0, d_ev = 0;
            detail::findLenCode(best_len, l_sym, l_eb, l_ev);
            detail::findDistCode(best_dist, d_sym, d_eb, d_ev);

            detail::emitFixedLitLen(bw, l_sym);
            if (l_eb > 0) bw.writeBits(l_ev, l_eb);
            bw.writeHuffMSB(d_sym, 5);
            if (d_eb > 0) bw.writeBits(d_ev, d_eb);

            const std::size_t end_step = i + best_len;
            ++i;
            while (i < end_step) {
                if (i + 4 <= len) {
                    const uint32_t h = hash4(i);
                    prev[i & WIN_MASK] = head[h];
                    head[h] = static_cast<int32_t>(i);
                }
                ++i;
            }
        } else {
            detail::emitFixedLitLen(bw, src[i]);
            ++i;
        }
    }

    // End of block (256)
    detail::emitFixedLitLen(bw, 256);

    // 8-byte RFC 1952 trailer: CRC32 + ISIZE
    const uint32_t crc = len > 0 ? crc32Update(0, src, len) : 0u;
    bw.writeU32LE(crc);
    bw.writeU32LE(static_cast<uint32_t>(len & 0xFFFFFFFFu));
    return std::move(bw.out);
}

} // namespace ve::impl::gzip
