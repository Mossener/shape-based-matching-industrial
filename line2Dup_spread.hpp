#ifndef LINE2DUP_SPREAD_HPP
#define LINE2DUP_SPREAD_HPP

#include <opencv2/core.hpp>
#include "mipp.h"

#include <algorithm>
#include <cstdint>

namespace line2Dup {
namespace detail {

// Conservatively reject shared parent allocations, including overlapping ROIs
// and externally backed Mats. Integer address comparisons avoid comparing
// unrelated C++ pointers relationally.
inline bool spreadStorageOverlaps(const cv::Mat& a, const cv::Mat& b) {
    if (a.empty() || b.empty()) return false;
    const std::uintptr_t a_begin = reinterpret_cast<std::uintptr_t>(a.datastart);
    const std::uintptr_t a_end = reinterpret_cast<std::uintptr_t>(a.dataend);
    const std::uintptr_t b_begin = reinterpret_cast<std::uintptr_t>(b.datastart);
    const std::uintptr_t b_end = reinterpret_cast<std::uintptr_t>(b.dataend);
    return a_begin < b_end && b_begin < a_end;
}

inline void spreadOrRow(const unsigned char* src, unsigned char* dst, int width) {
    const int lanes = mipp::N<std::uint8_t>();
    int x = 0;
    for (; x <= width - lanes; x += lanes) {
        mipp::Reg<std::uint8_t> source, target;
        source.loadu(src + x);
        target.loadu(dst + x);
        source.orb(target).storeu(dst + x);
    }
    for (; x < width; ++x) dst[x] |= src[x];
}

// D[y,x] = OR S[y+dy,x+dx], 0 <= dx,dy < T; samples outside
// the source are zero. Values are direction bitmasks, never grayscale maxima.
// Existing dst/scratch allocations (including non-contiguous ROIs) are reused.
// Neither output may share storage with src or with the other output.
inline void spreadSeparable(const cv::Mat& src, cv::Mat& dst,
                            cv::Mat& scratch, int T) {
    CV_Assert(!src.empty() && src.dims == 2 && src.type() == CV_8UC1 && T > 0);
    CV_Assert(&src != &dst && &src != &scratch && &dst != &scratch);
    dst.create(src.size(), CV_8UC1);
    scratch.create(src.size(), CV_8UC1);
    CV_Assert(!spreadStorageOverlaps(src, dst));
    CV_Assert(!spreadStorageOverlaps(src, scratch));
    CV_Assert(!spreadStorageOverlaps(dst, scratch));

    const int rows = src.rows;
    const int cols = src.cols;
    const int horizontal = std::min(T, cols);
    const int vertical = std::min(T, rows);
    const int lanes = mipp::N<std::uint8_t>();

    // Horizontal pass: fuse all dx in [0, horizontal) per row while row stays in L1 cache.
    #pragma omp parallel for schedule(static) if(rows >= 256)
    for (int y = 0; y < rows; ++y) {
        const unsigned char* srow = src.ptr<unsigned char>(y);
        unsigned char* drow = scratch.ptr<unsigned char>(y);
        int x = 0;
        const int vec_end = cols - (horizontal - 1) - lanes;
        for (; x <= vec_end; x += lanes) {
            mipp::Reg<std::uint8_t> acc;
            acc.loadu(srow + x);
            for (int dx = 1; dx < horizontal; ++dx) {
                mipp::Reg<std::uint8_t> v;
                v.loadu(srow + x + dx);
                acc = acc.orb(v);
            }
            acc.storeu(drow + x);
        }
        for (; x < cols; ++x) {
            unsigned char acc = srow[x];
            const int lim = std::min(horizontal, cols - x);
            for (int dx = 1; dx < lim; ++dx) acc |= srow[x + dx];
            drow[x] = acc;
        }
    }

    // Vertical pass: fuse all dy in [0, vertical) per output row.
    #pragma omp parallel for schedule(static) if(rows >= 256)
    for (int y = 0; y < rows; ++y) {
        const int lim = std::min(vertical, rows - y);
        const unsigned char* s0 = scratch.ptr<unsigned char>(y);
        unsigned char* drow = dst.ptr<unsigned char>(y);
        int x = 0;
        for (; x <= cols - lanes; x += lanes) {
            mipp::Reg<std::uint8_t> acc;
            acc.loadu(s0 + x);
            for (int dy = 1; dy < lim; ++dy) {
                mipp::Reg<std::uint8_t> v;
                v.loadu(scratch.ptr<unsigned char>(y + dy) + x);
                acc = acc.orb(v);
            }
            acc.storeu(drow + x);
        }
        for (; x < cols; ++x) {
            unsigned char acc = s0[x];
            for (int dy = 1; dy < lim; ++dy) acc |= scratch.ptr<unsigned char>(y + dy)[x];
            drow[x] = acc;
        }
    }
}

} // namespace detail
} // namespace line2Dup

#endif // LINE2DUP_SPREAD_HPP
