#ifndef LINE2DUP_RESPONSE_HPP
#define LINE2DUP_RESPONSE_HPP

#include <opencv2/core.hpp>
#include "mipp.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <vector>

namespace line2Dup {
namespace detail {

// Fuse orientation response lookup and the TxT linear-memory permutation.
// Owns a small immutable table; frame-dependent storage belongs to memories.
class ResponseLUT {
public:
    explicit ResponseLUT(const unsigned char* originalLut256) {
        CV_Assert(originalLut256 != nullptr);
        std::memcpy(lut256_.data(), originalLut256, 256);
        for (int mask = 0; mask < 256; ++mask)
            for (int ori = 0; ori < 8; ++ori)
                lookup_[mask][ori] = std::max(originalLut256[32*ori+(mask&15)],
                    originalLut256[32*ori+16+(mask>>4)]);
    }

    void linearize(const cv::Mat& spread, std::vector<cv::Mat>& memories, int T) const {
        CV_Assert(spread.dims == 2 && !spread.empty() && spread.type() == CV_8UC1);
        CV_Assert(T > 0 && spread.rows % T == 0 && spread.cols % T == 0);
        const int memWidth = spread.cols / T;
        const int memHeight = spread.rows / T;
        const size_t memoryRows = size_t(T)*size_t(T);
        const size_t memoryCols = size_t(memHeight)*size_t(memWidth);
        CV_Assert(memoryRows <= size_t(std::numeric_limits<int>::max()) &&
                  memoryCols <= size_t(std::numeric_limits<int>::max()));
        memories.resize(8);
        for (auto& memory : memories)
            memory.create(int(memoryRows), int(memoryCols), CV_8UC1);

#if !defined(MIPP_NO_INTRINSICS) && defined(MIPP_AVX2)
        if ((T == 4 || T == 8) && (spread.cols % 32 == 0)) {
            const __m256i mask0f = _mm256_set1_epi8(0x0f);
            const __m256i shuf4 = _mm256_setr_epi8(
                0, 4, 8, 12,  1, 5, 9, 13,  2, 6, 10, 14,  3, 7, 11, 15,
                0, 4, 8, 12,  1, 5, 9, 13,  2, 6, 10, 14,  3, 7, 11, 15);
            const __m256i shuf8 = _mm256_setr_epi8(
                0, 8,  1, 9,  2, 10,  3, 11,  4, 12,  5, 13,  6, 14,  7, 15,
                0, 8,  1, 9,  2, 10,  3, 11,  4, 12,  5, 13,  6, 14,  7, 15);
            #pragma omp parallel for schedule(static) if(spread.total() >= 65536)
            for (int ori = 0; ori < 8; ++ori) {
                const __m128i lo128 = _mm_loadu_si128(
                    reinterpret_cast<const __m128i*>(lut256_.data() + 32 * ori));
                const __m128i hi128 = _mm_loadu_si128(
                    reinterpret_cast<const __m128i*>(lut256_.data() + 32 * ori + 16));
                const __m256i lut_lo = _mm256_broadcastsi128_si256(lo128);
                const __m256i lut_hi = _mm256_broadcastsi128_si256(hi128);
                cv::Mat& mem = memories[ori];
                if (T == 4) {
                    for (int sy = 0; sy < 4; ++sy) {
                        unsigned char* out0 = mem.ptr<unsigned char>(sy * 4 + 0);
                        unsigned char* out1 = mem.ptr<unsigned char>(sy * 4 + 1);
                        unsigned char* out2 = mem.ptr<unsigned char>(sy * 4 + 2);
                        unsigned char* out3 = mem.ptr<unsigned char>(sy * 4 + 3);
                        for (int y = sy; y < spread.rows; y += 4) {
                            const unsigned char* src = spread.ptr<unsigned char>(y);
                            for (int x = 0; x < spread.cols; x += 32) {
                                const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + x));
                                const __m256i lo = _mm256_and_si256(v, mask0f);
                                const __m256i hi = _mm256_and_si256(_mm256_srli_epi16(v, 4), mask0f);
                                const __m256i r = _mm256_max_epu8(_mm256_shuffle_epi8(lut_lo, lo),
                                                                  _mm256_shuffle_epi8(lut_hi, hi));
                                const __m256i d = _mm256_shuffle_epi8(r, shuf4);
                                // Permute 32-bit lanes across 128-bit halves so each phase has 8 contiguous bytes
                                // d has [p0_lo, p1_lo, p2_lo, p3_lo | p0_hi, p1_hi, p2_hi, p3_hi]
                                const __m256i p = _mm256_permutevar8x32_epi32(d, _mm256_setr_epi32(0, 4, 1, 5, 2, 6, 3, 7));
                                alignas(32) std::uint64_t q[4];
                                _mm256_store_si256(reinterpret_cast<__m256i*>(q), p);
                                std::memcpy(out0, &q[0], 8); out0 += 8;
                                std::memcpy(out1, &q[1], 8); out1 += 8;
                                std::memcpy(out2, &q[2], 8); out2 += 8;
                                std::memcpy(out3, &q[3], 8); out3 += 8;
                            }
                        }
                    }
                } else { // T == 8
                    for (int sy = 0; sy < 8; ++sy) {
                        unsigned char* out[8];
                        for (int sx = 0; sx < 8; ++sx)
                            out[sx] = mem.ptr<unsigned char>(sy * 8 + sx);
                        for (int y = sy; y < spread.rows; y += 8) {
                            const unsigned char* src = spread.ptr<unsigned char>(y);
                            for (int x = 0; x < spread.cols; x += 32) {
                                const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + x));
                                const __m256i lo = _mm256_and_si256(v, mask0f);
                                const __m256i hi = _mm256_and_si256(_mm256_srli_epi16(v, 4), mask0f);
                                const __m256i r = _mm256_max_epu8(_mm256_shuffle_epi8(lut_lo, lo),
                                                                  _mm256_shuffle_epi8(lut_hi, hi));
                                const __m256i d = _mm256_shuffle_epi8(r, shuf8);
                                alignas(32) unsigned short lanes[16];
                                _mm256_store_si256(reinterpret_cast<__m256i*>(lanes), d);
                                for (int sx = 0; sx < 8; ++sx) {
                                    std::memcpy(out[sx], &lanes[sx], 2);
                                    std::memcpy(out[sx] + 2, &lanes[sx + 8], 2);
                                    out[sx] += 4;
                                }
                            }
                        }
                    }
                }
            }
            return;
        }
#endif
#if !defined(MIPP_NO_INTRINSICS) && (defined(MIPP_SSE) || defined(MIPP_AVX) || defined(MIPP_AVX512)) && (defined(__SSSE3__) || defined(__AVX2__))
        if ((T == 4 || T == 8) && (spread.cols % 16 == 0)) {
            const __m128i mask0f = _mm_set1_epi8(0x0f);
            const __m128i shuf4 = _mm_setr_epi8(
                0, 4, 8, 12,  1, 5, 9, 13,  2, 6, 10, 14,  3, 7, 11, 15);
            const __m128i shuf8 = _mm_setr_epi8(
                0, 8,  1, 9,  2, 10,  3, 11,  4, 12,  5, 13,  6, 14,  7, 15);
            #pragma omp parallel for schedule(static) if(spread.total() >= 65536)
            for (int ori = 0; ori < 8; ++ori) {
                const __m128i lut_lo = _mm_loadu_si128(
                    reinterpret_cast<const __m128i*>(lut256_.data() + 32 * ori));
                const __m128i lut_hi = _mm_loadu_si128(
                    reinterpret_cast<const __m128i*>(lut256_.data() + 32 * ori + 16));
                cv::Mat& mem = memories[ori];
                if (T == 4) {
                    for (int sy = 0; sy < 4; ++sy) {
                        unsigned char* out0 = mem.ptr<unsigned char>(sy * 4 + 0);
                        unsigned char* out1 = mem.ptr<unsigned char>(sy * 4 + 1);
                        unsigned char* out2 = mem.ptr<unsigned char>(sy * 4 + 2);
                        unsigned char* out3 = mem.ptr<unsigned char>(sy * 4 + 3);
                        for (int y = sy; y < spread.rows; y += 4) {
                            const unsigned char* src = spread.ptr<unsigned char>(y);
                            for (int x = 0; x < spread.cols; x += 16) {
                                const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + x));
                                const __m128i lo = _mm_and_si128(v, mask0f);
                                const __m128i hi = _mm_and_si128(_mm_srli_epi16(v, 4), mask0f);
                                const __m128i r = _mm_max_epu8(_mm_shuffle_epi8(lut_lo, lo),
                                                               _mm_shuffle_epi8(lut_hi, hi));
                                const __m128i d = _mm_shuffle_epi8(r, shuf4);
                                alignas(16) unsigned int lanes4[4];
                                _mm_store_si128(reinterpret_cast<__m128i*>(lanes4), d);
                                std::memcpy(out0, &lanes4[0], 4); out0 += 4;
                                std::memcpy(out1, &lanes4[1], 4); out1 += 4;
                                std::memcpy(out2, &lanes4[2], 4); out2 += 4;
                                std::memcpy(out3, &lanes4[3], 4); out3 += 4;
                            }
                        }
                    }
                } else { // T == 8
                    for (int sy = 0; sy < 8; ++sy) {
                        unsigned char* out[8];
                        for (int sx = 0; sx < 8; ++sx)
                            out[sx] = mem.ptr<unsigned char>(sy * 8 + sx);
                        for (int y = sy; y < spread.rows; y += 8) {
                            const unsigned char* src = spread.ptr<unsigned char>(y);
                            for (int x = 0; x < spread.cols; x += 16) {
                                const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + x));
                                const __m128i lo = _mm_and_si128(v, mask0f);
                                const __m128i hi = _mm_and_si128(_mm_srli_epi16(v, 4), mask0f);
                                const __m128i r = _mm_max_epu8(_mm_shuffle_epi8(lut_lo, lo),
                                                               _mm_shuffle_epi8(lut_hi, hi));
                                const __m128i d = _mm_shuffle_epi8(r, shuf8);
                                alignas(16) unsigned short lanes[8];
                                _mm_store_si128(reinterpret_cast<__m128i*>(lanes), d);
                                for (int sx = 0; sx < 8; ++sx) {
                                    std::memcpy(out[sx], &lanes[sx], 2);
                                    out[sx] += 2;
                                }
                            }
                        }
                    }
                }
            }
            return;
        }
#endif

        // Generic fallback: A destination row is contiguous: retain eight output
        // pointers while gathering its source phase.
        int row = 0;
        for (int sy = 0; sy < T; ++sy)
            for (int sx = 0; sx < T; ++sx, ++row) {
                std::array<unsigned char*,8> out;
                for (int ori = 0; ori < 8; ++ori)
                    out[ori] = memories[ori].ptr<unsigned char>(row);
                for (int y = sy; y < spread.rows; y += T) {
                    const unsigned char* src = spread.ptr<unsigned char>(y);
                    for (int x = sx; x < spread.cols; x += T) {
                        const auto& response = lookup_[src[x]];
                        for (int ori = 0; ori < 8; ++ori) *out[ori]++ = response[ori];
                    }
                }
            }
    }

private:
    std::array<unsigned char, 256> lut256_;
    std::array<std::array<unsigned char,8>,256> lookup_;
};

} // namespace detail
} // namespace line2Dup

#endif
