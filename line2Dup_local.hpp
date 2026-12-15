#ifndef LINE2DUP_LOCAL_HPP
#define LINE2DUP_LOCAL_HPP

#include "line2Dup_search.hpp"
#include "mipp.h"
#include <cmath>
#include <cstddef>

#if !defined(MIPP_NO_INTRINSICS) && (defined(MIPP_SSE) || defined(MIPP_AVX) || defined(MIPP_AVX512))
#define SBM_HAS_X86_SSE 1
#endif
#if !defined(MIPP_NO_INTRINSICS) && defined(MIPP_AVX2)
#define SBM_HAS_X86_AVX2 1
#endif

namespace line2Dup {
namespace detail {

// Exact minimum raw integer score needed to satisfy similarityScore(raw, total_features) >= threshold.
inline unsigned minRawAtLeast(int total_features, float threshold) {
    if (threshold <= 0.f) return 0;
    const unsigned max_raw = static_cast<unsigned>(4 * total_features);
    if (threshold > 100.f) return max_raw + 1;
    double est = std::floor(static_cast<double>(threshold) * static_cast<double>(max_raw) / 100.0);
    unsigned r = est <= 0.0 ? 0u : (est >= max_raw ? max_raw : static_cast<unsigned>(est));
    while (r > 0 && similarityScore(r - 1, total_features) >= threshold) --r;
    while (r <= max_raw && similarityScore(r, total_features) < threshold) ++r;
    return r;
}

// Exact minimum raw integer score needed to satisfy similarityScore(raw, total_features) > threshold.
inline unsigned minRawGreaterThan(int total_features, float threshold) {
    if (threshold < 0.f) return 0;
    const unsigned max_raw = static_cast<unsigned>(4 * total_features);
    if (threshold >= 100.f) return max_raw + 1;
    double est = std::floor(static_cast<double>(threshold) * static_cast<double>(max_raw) / 100.0);
    unsigned r = est <= 0.0 ? 0u : (est >= max_raw ? max_raw : static_cast<unsigned>(est));
    while (r > 0 && similarityScore(r - 1, total_features) > threshold) --r;
    while (r <= max_raw && similarityScore(r, total_features) <= threshold) ++r;
    return r;
}

// Each stream addresses one valid feature at the patch's top-left position.
// The caller guarantees all 16 columns of all 16 rows are readable. Skipped
// features do not enter streams, but remain in the score denominator.
// When min_raw_keep > 0, any row whose admissible upper bound cannot reach
// max(best.raw + 1, min_raw_keep) terminates early (exact for callers that
// discard candidates below min_raw_keep).
inline LocalMaximum localMaximum16x16(const unsigned char* const* streams,
                                     std::size_t valid_count,
                                     std::ptrdiff_t row_stride, int total_features,
                                     unsigned min_raw_keep = 0) {
    CV_Assert(total_features > 0 && total_features < 8192);
    CV_Assert(valid_count <= static_cast<std::size_t>(total_features) && row_stride > 0);
    CV_Assert(valid_count == 0 || streams != nullptr);
    LocalMaximum best;
    if (valid_count == 0 || valid_count * 4 < min_raw_keep) return best;
    for (int row = 0; row < 16; ++row) {
        const std::ptrdiff_t row_off = static_cast<std::ptrdiff_t>(row) * row_stride;
        const unsigned required = best.raw + 1 > min_raw_keep ? best.raw + 1 : min_raw_keep;
#if defined(SBM_HAS_X86_SSE)
        const __m128i zero = _mm_setzero_si128();
        __m128i low = zero, high = zero;
        bool pruned = false;
        if (valid_count < 64) {
            __m128i acc8 = zero;
            for (std::size_t i = 0; i < valid_count; ++i) {
                const __m128i response = _mm_loadu_si128(
                    reinterpret_cast<const __m128i*>(streams[i] + row_off));
                acc8 = _mm_add_epi8(acc8, response);
            }
            low = _mm_unpacklo_epi8(acc8, zero);
            high = _mm_unpackhi_epi8(acc8, zero);
        } else {
            // Up to 63 features sum safely in 8-bit lanes (63 * 4 = 252 <= 255).
            std::size_t i = 0;
            while (i < valid_count) {
                const std::size_t batch = (valid_count - i < 63) ? (valid_count - i) : 63;
                __m128i acc8 = zero;
                for (std::size_t k = 0; k < batch; ++k) {
                    const __m128i response = _mm_loadu_si128(
                        reinterpret_cast<const __m128i*>(streams[i + k] + row_off));
                    acc8 = _mm_add_epi8(acc8, response);
                }
                low = _mm_add_epi16(low, _mm_unpacklo_epi8(acc8, zero));
                high = _mm_add_epi16(high, _mm_unpackhi_epi8(acc8, zero));
                i += batch;
                if (i < valid_count) {
                    const unsigned max_rem = static_cast<unsigned>((valid_count - i) * 4);
                    if (required > max_rem) {
                        const unsigned cut = required - max_rem;
                        if (cut <= 32767) {
                            const __m128i cut_m1 = _mm_set1_epi16(static_cast<short>(cut - 1));
                            const __m128i alive = _mm_or_si128(
                                _mm_cmpgt_epi16(low, cut_m1),
                                _mm_cmpgt_epi16(high, cut_m1));
                            if (_mm_movemask_epi8(alive) == 0) {
                                pruned = true;
                                break;
                            }
                        }
                    }
                }
            }
        }
        if (pruned) continue;
        // Fast reject if no column in this row beats best.raw (and meets min_raw_keep).
        if (required <= 32767) {
            const __m128i req_m1 = _mm_set1_epi16(static_cast<short>(required - 1));
            const __m128i better = _mm_or_si128(
                _mm_cmpgt_epi16(low, req_m1),
                _mm_cmpgt_epi16(high, req_m1));
            if (_mm_movemask_epi8(better) == 0) continue;
        }
        alignas(16) unsigned short values[16];
        _mm_store_si128(reinterpret_cast<__m128i*>(values), low);
        _mm_store_si128(reinterpret_cast<__m128i*>(values + 8), high);
#else
        unsigned short values[16];
        for (int col = 0; col < 16; ++col) {
            unsigned sum = 0;
            for (std::size_t i = 0; i < valid_count; ++i)
                sum += streams[i][row_off + col];
            values[col] = static_cast<unsigned short>(sum);
        }
#endif
        for (int col = 0; col < 16; ++col) {
            if (values[col] > best.raw) {
                best.raw = values[col]; best.row = row; best.col = col;
            }
        }
    }
    if (best.raw != 0) best.score = similarityScore(best.raw, total_features);
    return best;
}

} // namespace detail
} // namespace line2Dup
#endif
