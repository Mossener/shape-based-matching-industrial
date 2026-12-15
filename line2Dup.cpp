#include "line2Dup.h"
#include "line2Dup_spread.hpp"
#include "line2Dup_response.hpp"
#include "line2Dup_search.hpp"
#include "line2Dup_local.hpp"
#include "line2Dup_matches.hpp"
#ifdef _OPENMP
#include <omp.h>
#endif
#include <iostream>

using namespace std;
using namespace cv;

#include <chrono>
class Timer
{
public:
    Timer() : beg_(clock_::now()) {}
    void reset() { beg_ = clock_::now(); }
    double elapsed() const {
        return std::chrono::duration_cast<second_>
            (clock_::now() - beg_).count(); }
    void out(std::string message = ""){
        double t = elapsed();
        std::cout << message << "\nelasped time:" << t << "s\n" << std::endl;
        reset();
    }
private:
    typedef std::chrono::high_resolution_clock clock_;
    typedef std::chrono::duration<double, std::ratio<1> > second_;
    std::chrono::time_point<clock_> beg_;
};

namespace line2Dup
{
/**
 * \brief Get the label [0,8) of the single bit set in quantized.
 */
static inline int getLabel(int quantized)
{
    switch (quantized)
    {
    case 1:
        return 0;
    case 2:
        return 1;
    case 4:
        return 2;
    case 8:
        return 3;
    case 16:
        return 4;
    case 32:
        return 5;
    case 64:
        return 6;
    case 128:
        return 7;
    default:
        CV_Error(Error::StsBadArg, "Invalid value of quantized parameter");
        return -1; //avoid warning
    }
}

void Feature::read(const FileNode &fn)
{
    FileNodeIterator fni = fn.begin();
    fni >> x >> y >> label;
}

void Feature::write(FileStorage &fs) const
{
    fs << "[:" << x << y << label << "]";
}

void Template::read(const FileNode &fn)
{
    width = fn["width"];
    height = fn["height"];
    tl_x = fn["tl_x"];
    tl_y = fn["tl_y"];
    pyramid_level = fn["pyramid_level"];

    FileNode features_fn = fn["features"];
    features.resize(features_fn.size());
    FileNodeIterator it = features_fn.begin(), it_end = features_fn.end();
    for (int i = 0; it != it_end; ++it, ++i)
    {
        features[i].read(*it);
    }
}

void Template::write(FileStorage &fs) const
{
    fs << "width" << width;
    fs << "height" << height;
    fs << "tl_x" << tl_x;
    fs << "tl_y" << tl_y;
    fs << "pyramid_level" << pyramid_level;

    fs << "features"
       << "[";
    for (int i = 0; i < (int)features.size(); ++i)
    {
        features[i].write(fs);
    }
    fs << "]"; // features
}

static Rect cropTemplates(std::vector<Template> &templates)
{
    int min_x = std::numeric_limits<int>::max();
    int min_y = std::numeric_limits<int>::max();
    int max_x = std::numeric_limits<int>::min();
    int max_y = std::numeric_limits<int>::min();

    // First pass: find min/max feature x,y over all pyramid levels and modalities
    for (int i = 0; i < (int)templates.size(); ++i)
    {
        Template &templ = templates[i];

        for (int j = 0; j < (int)templ.features.size(); ++j)
        {
            int x = templ.features[j].x << templ.pyramid_level;
            int y = templ.features[j].y << templ.pyramid_level;
            min_x = std::min(min_x, x);
            min_y = std::min(min_y, y);
            max_x = std::max(max_x, x);
            max_y = std::max(max_y, y);
        }
    }

    /// @todo Why require even min_x, min_y?
    if (min_x % 2 == 1)
        --min_x;
    if (min_y % 2 == 1)
        --min_y;

    // Second pass: set width/height and shift all feature positions
    for (int i = 0; i < (int)templates.size(); ++i)
    {
        Template &templ = templates[i];
        templ.width = (max_x - min_x) >> templ.pyramid_level;
        templ.height = (max_y - min_y) >> templ.pyramid_level;
        templ.tl_x = min_x >> templ.pyramid_level;
        templ.tl_y = min_y  >> templ.pyramid_level;

        for (int j = 0; j < (int)templ.features.size(); ++j)
        {
            templ.features[j].x -= templ.tl_x;
            templ.features[j].y -= templ.tl_y;
        }
    }

    return Rect(min_x, min_y, max_x - min_x, max_y - min_y);
}

bool ColorGradientPyramid::selectScatteredFeatures(const std::vector<Candidate> &candidates,
                                                   std::vector<Feature> &features,
                                                   size_t num_features, float distance)
{
    features.clear();
    float distance_sq = distance * distance;
    int i = 0;

    bool first_select = true;

    while(true)
    {
        Candidate c = candidates[i];

        // Add if sufficient distance away from any previously chosen feature
        bool keep = true;
        for (int j = 0; (j < (int)features.size()) && keep; ++j)
        {
            Feature f = features[j];
            keep = (c.f.x - f.x) * (c.f.x - f.x) + (c.f.y - f.y) * (c.f.y - f.y) >= distance_sq;
        }
        if (keep)
            features.push_back(c.f);

        if (++i == (int)candidates.size()){
            bool num_ok = features.size() >= num_features;

            if(first_select){
                if(num_ok){
                    features.clear(); // we don't want too many first time
                    i = 0;
                    distance += 1.0f;
                    distance_sq = distance * distance;
                    continue;
                }else{
                    first_select = false;
                }
            }

            // Start back at beginning, and relax required distance
            i = 0;
            distance -= 1.0f;
            distance_sq = distance * distance;
             if (num_ok || distance < 3){
                 break;
             }
        }
    }
    return true;
}

/****************************************************************************************\
*                                                         Color gradient ColorGradient                                                                        *
\****************************************************************************************/

#if defined(_MSC_VER)
#include <intrin.h>
#endif

static inline int ctz64(uint64_t x)
{
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_ctzll(x);
#elif defined(_MSC_VER) && defined(_M_X64)
    unsigned long idx = 0;
    _BitScanForward64(&idx, x);
    return static_cast<int>(idx);
#else
    int idx = 0;
    while ((x & 1ULL) == 0) { x >>= 1; ++idx; }
    return idx;
#endif
}

void hysteresisGradient(Mat &magnitude, Mat &quantized_angle,
                        Mat &angle, float threshold, Mat *scratch = nullptr)
{
    // Quantize 360 degree range of orientations into 16 buckets
    // Note that [0, 11.25), [348.75, 360) both get mapped in the end to label 0,
    // for stability of horizontal and vertical features.
    Mat_<unsigned char> quantized_unfiltered = scratch ? Mat_<unsigned char>(*scratch) : Mat_<unsigned char>();
    angle.convertTo(quantized_unfiltered, CV_8U, 16.0 / 360.0);
    if (scratch) *scratch = quantized_unfiltered;

    const int rows = angle.rows;
    const int cols = angle.cols;
    // Zero out top and bottom rows
    memset(quantized_unfiltered.ptr(), 0, cols);
    memset(quantized_unfiltered.ptr(rows - 1), 0, cols);
    // Zero out first and last columns, and mask interior 16 buckets into 8 orientations
    quantized_unfiltered(0, 0) = 0;
    quantized_unfiltered(0, cols - 1) = 0;
    quantized_unfiltered(rows - 1, 0) = 0;
    quantized_unfiltered(rows - 1, cols - 1) = 0;
    #pragma omp parallel for schedule(static) if(rows >= 256)
    for (int r = 1; r < rows - 1; ++r)
    {
        uchar *quant_r = quantized_unfiltered.ptr<uchar>(r);
        quant_r[0] = 0;
        quant_r[cols - 1] = 0;
        int c = 1;
#if defined(SBM_HAS_X86_SSE)
        const __m128i mask7 = _mm_set1_epi8(7);
        for (; c <= cols - 1 - 16; c += 16)
        {
            __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(quant_r + c));
            _mm_storeu_si128(reinterpret_cast<__m128i *>(quant_r + c), _mm_and_si128(v, mask7));
        }
#endif
        for (; c < cols - 1; ++c)
            quant_r[c] &= 7;
    }

    // Filter the raw quantized image. Only accept pixels where the magnitude is above some
    // threshold, and there is local agreement (>= 5 of 9 votes) on the quantization.
    // Reuse quantized_angle buffer across frames instead of reallocating via Mat::zeros.
    quantized_angle.create(angle.size(), CV_8U);
    memset(quantized_angle.ptr(0), 0, cols);
    memset(quantized_angle.ptr(rows - 1), 0, cols);

    // SWAR 64-bit histogram: each bin b in [0,7] occupies byte b of a uint64_t.
    // Max sum per byte is 9; adding 3 sets bit 3 (0x08) iff count >= 5.
    // Since total votes == 9, at most one bin can have >= 5 votes (strict majority).
    static const uint64_t VOTE_BIT[8] = {
        1ULL << 0,  1ULL << 8,  1ULL << 16, 1ULL << 24,
        1ULL << 32, 1ULL << 40, 1ULL << 48, 1ULL << 56
    };
    const size_t qstep = quantized_unfiltered.step1();

    #pragma omp parallel for schedule(static) if(rows >= 256)
    for (int r = 1; r < rows - 1; ++r)
    {
        const float *mag_r = magnitude.ptr<float>(r);
        uchar *dst_r = quantized_angle.ptr<uchar>(r);
        const uchar *q_prev = quantized_unfiltered.ptr<uchar>(r - 1);
        const uchar *q_curr = q_prev + qstep;
        const uchar *q_next = q_curr + qstep;
        dst_r[0] = 0;
        dst_r[cols - 1] = 0;

        int c = 1;
#if defined(SBM_HAS_X86_SSE)
        const __m128 thresh_v = _mm_set1_ps(threshold);
        for (; c <= cols - 1 - 4; c += 4)
        {
            int mask = _mm_movemask_ps(_mm_cmpgt_ps(_mm_loadu_ps(mag_r + c), thresh_v));
            if (mask == 0)
            {
                dst_r[c] = 0;
                dst_r[c + 1] = 0;
                dst_r[c + 2] = 0;
                dst_r[c + 3] = 0;
                continue;
            }
            for (int k = 0; k < 4; ++k)
            {
                if ((mask & (1 << k)) == 0)
                {
                    dst_r[c + k] = 0;
                    continue;
                }
                const int cc = c + k;
                const uint64_t h =
                    VOTE_BIT[q_prev[cc - 1]] + VOTE_BIT[q_prev[cc]] + VOTE_BIT[q_prev[cc + 1]] +
                    VOTE_BIT[q_curr[cc - 1]] + VOTE_BIT[q_curr[cc]] + VOTE_BIT[q_curr[cc + 1]] +
                    VOTE_BIT[q_next[cc - 1]] + VOTE_BIT[q_next[cc]] + VOTE_BIT[q_next[cc + 1]];
                const uint64_t ge5 = (h + 0x0303030303030303ULL) & 0x0808080808080808ULL;
                dst_r[cc] = ge5 ? static_cast<uchar>(1u << (ctz64(ge5) >> 3)) : 0;
            }
        }
#endif
        for (; c < cols - 1; ++c)
        {
            if (mag_r[c] > threshold)
            {
                const uint64_t h =
                    VOTE_BIT[q_prev[c - 1]] + VOTE_BIT[q_prev[c]] + VOTE_BIT[q_prev[c + 1]] +
                    VOTE_BIT[q_curr[c - 1]] + VOTE_BIT[q_curr[c]] + VOTE_BIT[q_curr[c + 1]] +
                    VOTE_BIT[q_next[c - 1]] + VOTE_BIT[q_next[c]] + VOTE_BIT[q_next[c + 1]];
                const uint64_t ge5 = (h + 0x0303030303030303ULL) & 0x0808080808080808ULL;
                dst_r[c] = ge5 ? static_cast<uchar>(1u << (ctz64(ge5) >> 3)) : 0;
            }
            else
            {
                dst_r[c] = 0;
            }
        }
    }
}

struct GradientScratch
{
    Mat smoothed, sobel_dx, sobel_dy, sobel_ag, sobel_3dx, sobel_3dy;
    Mat magnitude_dx, magnitude_dy;
    Mat quantized_unfiltered, mag_pass, response_low, response_high;
};

// L2-cache-tiled single-channel orientation quantization for Detector::match().
// Eliminates full-image CV_32F dx/dy/magnitude/angle_ori DRAM traffic (saving ~80 MB on 5MP)
// while remaining 100% bit-exact to quantizedOrientations + hysteresisGradient.
static void quantizedOrientationsGrayMatch(const Mat &src, Mat &quantized_angle,
                                           float weak_threshold, GradientScratch &buffers)
{
    Mat &smoothed = buffers.smoothed;
    static const int KERNEL_SIZE = 7;
    const int rows = src.rows;
    const int cols = src.cols;

#ifdef _OPENMP
    if (rows >= 256 && omp_get_max_threads() > 1)
    {
        smoothed.create(src.size(), src.type());
        const int radius = KERNEL_SIZE / 2;
        const int nt = std::min(omp_get_max_threads(), rows / 64);
        #pragma omp parallel num_threads(nt)
        {
            const int tid = omp_get_thread_num();
            const int r0 = (rows * tid) / nt;
            const int r1 = (rows * (tid + 1)) / nt;
            const int top = std::max(0, r0 - radius);
            const int bot = std::min(rows, r1 + radius);
            Mat strip_out;
            GaussianBlur(src.rowRange(top, bot), strip_out, Size(KERNEL_SIZE, KERNEL_SIZE), 0, 0, BORDER_REPLICATE);
            strip_out.rowRange(r0 - top, r1 - top).copyTo(smoothed.rowRange(r0, r1));
        }
    }
    else
#endif
    {
        GaussianBlur(src, smoothed, Size(KERNEL_SIZE, KERNEL_SIZE), 0, 0, BORDER_REPLICATE);
    }

    buffers.quantized_unfiltered.create(src.size(), CV_8U);
    buffers.mag_pass.create(src.size(), CV_8U);
    Mat &qu = buffers.quantized_unfiltered;
    Mat &mag_pass = buffers.mag_pass;
    const float thresh_sq = weak_threshold * weak_threshold;

    static const int STRIP_H = 64;
    const int num_strips = (rows + STRIP_H - 1) / STRIP_H;

    #pragma omp parallel if(rows >= 256)
    {
        Mat strip_dx, strip_dy, strip_ag;
        #pragma omp for schedule(static)
        for (int s = 0; s < num_strips; ++s)
        {
            const int r0 = s * STRIP_H;
            const int r1 = std::min(rows, r0 + STRIP_H);
            const int sh = r1 - r0;
            strip_dx.create(sh, cols, CV_32F);
            strip_dy.create(sh, cols, CV_32F);
            strip_ag.create(sh, cols, CV_32F);

            for (int lr = 0; lr < sh; ++lr)
            {
                const int r = r0 + lr;
                const uchar *p0 = smoothed.ptr<uchar>(r > 0 ? r - 1 : 0);
                const uchar *p1 = smoothed.ptr<uchar>(r);
                const uchar *p2 = smoothed.ptr<uchar>(r + 1 < rows ? r + 1 : rows - 1);
                float *dx_r = strip_dx.ptr<float>(lr);
                float *dy_r = strip_dy.ptr<float>(lr);
                uchar *mp_r = mag_pass.ptr<uchar>(r);

                if (cols > 0)
                {
                    const int c1 = cols > 1 ? 1 : 0;
                    const float gx = static_cast<float>((p0[c1] - p0[0]) + 2 * (p1[c1] - p1[0]) + (p2[c1] - p2[0]));
                    const float gy = static_cast<float>((p2[0] - p0[0]) + 2 * (p2[0] - p0[0]) + (p2[c1] - p0[c1]));
                    dx_r[0] = gx;
                    dy_r[0] = gy;
                    mp_r[0] = (gx * gx + gy * gy > thresh_sq) ? 255 : 0;
                }

                int c = 1;
#if defined(SBM_HAS_X86_SSE)
                const __m128i zero = _mm_setzero_si128();
                const __m128 thresh_v = _mm_set1_ps(thresh_sq);
                for (; c <= cols - 1 - 8; c += 8)
                {
                    const __m128i a0 = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p0 + c - 1)), zero);
                    const __m128i a1 = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p0 + c)), zero);
                    const __m128i a2 = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p0 + c + 1)), zero);
                    const __m128i b0 = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p1 + c - 1)), zero);
                    const __m128i b2 = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p1 + c + 1)), zero);
                    const __m128i c0 = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p2 + c - 1)), zero);
                    const __m128i c1 = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p2 + c)), zero);
                    const __m128i c2 = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p2 + c + 1)), zero);

                    const __m128i gx16 = _mm_add_epi16(
                        _mm_add_epi16(_mm_sub_epi16(a2, a0), _mm_sub_epi16(c2, c0)),
                        _mm_slli_epi16(_mm_sub_epi16(b2, b0), 1));
                    const __m128i gy16 = _mm_add_epi16(
                        _mm_add_epi16(_mm_sub_epi16(c0, a0), _mm_sub_epi16(c2, a2)),
                        _mm_slli_epi16(_mm_sub_epi16(c1, a1), 1));

                    const __m128i gx_s = _mm_cmpgt_epi16(zero, gx16);
                    const __m128i gy_s = _mm_cmpgt_epi16(zero, gy16);
                    const __m128 gx_lo = _mm_cvtepi32_ps(_mm_unpacklo_epi16(gx16, gx_s));
                    const __m128 gx_hi = _mm_cvtepi32_ps(_mm_unpackhi_epi16(gx16, gx_s));
                    const __m128 gy_lo = _mm_cvtepi32_ps(_mm_unpacklo_epi16(gy16, gy_s));
                    const __m128 gy_hi = _mm_cvtepi32_ps(_mm_unpackhi_epi16(gy16, gy_s));

                    _mm_storeu_ps(dx_r + c, gx_lo);
                    _mm_storeu_ps(dx_r + c + 4, gx_hi);
                    _mm_storeu_ps(dy_r + c, gy_lo);
                    _mm_storeu_ps(dy_r + c + 4, gy_hi);

                    const __m128i cmp_lo = _mm_castps_si128(_mm_cmpgt_ps(_mm_add_ps(_mm_mul_ps(gx_lo, gx_lo), _mm_mul_ps(gy_lo, gy_lo)), thresh_v));
                    const __m128i cmp_hi = _mm_castps_si128(_mm_cmpgt_ps(_mm_add_ps(_mm_mul_ps(gx_hi, gx_hi), _mm_mul_ps(gy_hi, gy_hi)), thresh_v));
                    const __m128i cmp16 = _mm_packs_epi32(cmp_lo, cmp_hi);
                    const __m128i cmp8 = _mm_packs_epi16(cmp16, zero);
                    _mm_storel_epi64(reinterpret_cast<__m128i*>(mp_r + c), cmp8);
                }
#endif
                for (; c < cols - 1; ++c)
                {
                    const float gx = static_cast<float>((p0[c + 1] - p0[c - 1]) + 2 * (p1[c + 1] - p1[c - 1]) + (p2[c + 1] - p2[c - 1]));
                    const float gy = static_cast<float>((p2[c - 1] - p0[c - 1]) + 2 * (p2[c] - p0[c]) + (p2[c + 1] - p0[c + 1]));
                    dx_r[c] = gx;
                    dy_r[c] = gy;
                    mp_r[c] = (gx * gx + gy * gy > thresh_sq) ? 255 : 0;
                }

                if (cols > 1)
                {
                    const int cm1 = cols - 2;
                    const int cl = cols - 1;
                    const float gx = static_cast<float>((p0[cl] - p0[cm1]) + 2 * (p1[cl] - p1[cm1]) + (p2[cl] - p2[cm1]));
                    const float gy = static_cast<float>((p2[cm1] - p0[cm1]) + 2 * (p2[cl] - p0[cl]) + (p2[cl] - p0[cl]));
                    dx_r[cl] = gx;
                    dy_r[cl] = gy;
                    mp_r[cl] = (gx * gx + gy * gy > thresh_sq) ? 255 : 0;
                }
            }

            phase(strip_dx, strip_dy, strip_ag, true);
            Mat qu_strip = qu.rowRange(r0, r1);
            strip_ag.convertTo(qu_strip, CV_8U, 16.0 / 360.0);

            for (int lr = 0; lr < sh; ++lr)
            {
                const int r = r0 + lr;
                uchar *qr = qu.ptr<uchar>(r);
                if (r == 0 || r == rows - 1)
                {
                    memset(qr, 0, cols);
                    continue;
                }
                qr[0] = 0;
                qr[cols - 1] = 0;
                int c = 1;
#if defined(SBM_HAS_X86_SSE)
                const __m128i mask7 = _mm_set1_epi8(7);
                for (; c <= cols - 1 - 16; c += 16)
                {
                    __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(qr + c));
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(qr + c), _mm_and_si128(v, mask7));
                }
#endif
                for (; c < cols - 1; ++c) qr[c] &= 7;
            }
        }
    }

    quantized_angle.create(src.size(), CV_8U);
    memset(quantized_angle.ptr(0), 0, cols);
    memset(quantized_angle.ptr(rows - 1), 0, cols);

    static const uint64_t VOTE_BIT[8] = {
        1ULL << 0,  1ULL << 8,  1ULL << 16, 1ULL << 24,
        1ULL << 32, 1ULL << 40, 1ULL << 48, 1ULL << 56
    };
    const size_t qstep = qu.step1();

    #pragma omp parallel for schedule(static) if(rows >= 256)
    for (int r = 1; r < rows - 1; ++r)
    {
        const uchar *mp_r = mag_pass.ptr<uchar>(r);
        uchar *dst_r = quantized_angle.ptr<uchar>(r);
        const uchar *q_prev = qu.ptr<uchar>(r - 1);
        const uchar *q_curr = q_prev + qstep;
        const uchar *q_next = q_curr + qstep;
        dst_r[0] = 0;
        dst_r[cols - 1] = 0;

        int c = 1;
#if defined(SBM_HAS_X86_SSE)
        const __m128i zero128 = _mm_setzero_si128();
        for (; c <= cols - 1 - 16; c += 16)
        {
            const int mask = _mm_movemask_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(mp_r + c)));
            if (mask == 0)
            {
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst_r + c), zero128);
                continue;
            }
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst_r + c), zero128);
            unsigned m = static_cast<unsigned>(mask);
            while (m != 0)
            {
                const int k = ctz64(m);
                m &= (m - 1);
                const int cc = c + k;
                const uint64_t h =
                    VOTE_BIT[q_prev[cc - 1]] + VOTE_BIT[q_prev[cc]] + VOTE_BIT[q_prev[cc + 1]] +
                    VOTE_BIT[q_curr[cc - 1]] + VOTE_BIT[q_curr[cc]] + VOTE_BIT[q_curr[cc + 1]] +
                    VOTE_BIT[q_next[cc - 1]] + VOTE_BIT[q_next[cc]] + VOTE_BIT[q_next[cc + 1]];
                const uint64_t ge5 = (h + 0x0303030303030303ULL) & 0x0808080808080808ULL;
                if (ge5) dst_r[cc] = static_cast<uchar>(1u << (ctz64(ge5) >> 3));
            }
        }
#endif
        for (; c < cols - 1; ++c)
        {
            if (mp_r[c])
            {
                const uint64_t h =
                    VOTE_BIT[q_prev[c - 1]] + VOTE_BIT[q_prev[c]] + VOTE_BIT[q_prev[c + 1]] +
                    VOTE_BIT[q_curr[c - 1]] + VOTE_BIT[q_curr[c]] + VOTE_BIT[q_curr[c + 1]] +
                    VOTE_BIT[q_next[c - 1]] + VOTE_BIT[q_next[c]] + VOTE_BIT[q_next[c + 1]];
                const uint64_t ge5 = (h + 0x0303030303030303ULL) & 0x0808080808080808ULL;
                dst_r[c] = ge5 ? static_cast<uchar>(1u << (ctz64(ge5) >> 3)) : 0;
            }
            else
            {
                dst_r[c] = 0;
            }
        }
    }
}

static void quantizedOrientations(const Mat &src, Mat &magnitude,
                                  Mat &angle, Mat& angle_ori, float threshold,
                                  GradientScratch *workspace = nullptr)
{
    GradientScratch local;
    GradientScratch &buffers = workspace ? *workspace : local;
    Mat &smoothed = buffers.smoothed;
    // Compute horizontal and vertical image derivatives on all color channels separately
    static const int KERNEL_SIZE = 7;
    // For some reason cvSmooth/cv::GaussianBlur, cvSobel/cv::Sobel have different defaults for border handling...
#ifdef _OPENMP
    if (src.rows >= 256 && omp_get_max_threads() > 1)
    {
        smoothed.create(src.size(), src.type());
        const int radius = KERNEL_SIZE / 2;
        const int nt = std::min(omp_get_max_threads(), src.rows / 64);
        #pragma omp parallel num_threads(nt)
        {
            const int tid = omp_get_thread_num();
            const int r0 = (src.rows * tid) / nt;
            const int r1 = (src.rows * (tid + 1)) / nt;
            const int top = std::max(0, r0 - radius);
            const int bot = std::min(src.rows, r1 + radius);
            Mat strip_out;
            GaussianBlur(src.rowRange(top, bot), strip_out, Size(KERNEL_SIZE, KERNEL_SIZE), 0, 0, BORDER_REPLICATE);
            strip_out.rowRange(r0 - top, r1 - top).copyTo(smoothed.rowRange(r0, r1));
        }
    }
    else
#endif
    {
        GaussianBlur(src, smoothed, Size(KERNEL_SIZE, KERNEL_SIZE), 0, 0, BORDER_REPLICATE);
    }

    if(src.channels() == 1){
        Mat &sobel_dx = buffers.sobel_dx, &sobel_dy = buffers.sobel_dy, &sobel_ag = buffers.sobel_ag;
        sobel_dx.create(src.size(), CV_32F);
        sobel_dy.create(src.size(), CV_32F);
        magnitude.create(src.size(), CV_32F);
        sobel_ag.create(src.size(), CV_32F);

        // Fused single-pass 3x3 Sobel (BORDER_REPLICATE) + squared magnitude on CV_8UC1.
        // For 8-bit inputs, Sobel outputs are exact integers in [-1020, 1020], so int16
        // derivatives and float(dx)*float(dx) + float(dy)*float(dy) are bit-exact to CV_32F Sobel.
        const int rows = smoothed.rows;
        const int cols = smoothed.cols;
        #pragma omp parallel for schedule(static) if(rows >= 256)
        for (int r = 0; r < rows; ++r)
        {
            const uchar *p0 = smoothed.ptr<uchar>(r > 0 ? r - 1 : 0);
            const uchar *p1 = smoothed.ptr<uchar>(r);
            const uchar *p2 = smoothed.ptr<uchar>(r + 1 < rows ? r + 1 : rows - 1);
            float *dx_r = sobel_dx.ptr<float>(r);
            float *dy_r = sobel_dy.ptr<float>(r);
            float *mag_r = magnitude.ptr<float>(r);

            // Left border (c = 0, BORDER_REPLICATE)
            if (cols > 0)
            {
                const int c1 = cols > 1 ? 1 : 0;
                const float gx = static_cast<float>((p0[c1] - p0[0]) + 2 * (p1[c1] - p1[0]) + (p2[c1] - p2[0]));
                const float gy = static_cast<float>((p2[0] - p0[0]) + 2 * (p2[0] - p0[0]) + (p2[c1] - p0[c1]));
                dx_r[0] = gx;
                dy_r[0] = gy;
                mag_r[0] = gx * gx + gy * gy;
            }

            int c = 1;
#if defined(SBM_HAS_X86_SSE)
            const __m128i zero = _mm_setzero_si128();
            for (; c <= cols - 1 - 8; c += 8)
            {
                const __m128i a0 = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p0 + c - 1)), zero);
                const __m128i a1 = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p0 + c)), zero);
                const __m128i a2 = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p0 + c + 1)), zero);
                const __m128i b0 = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p1 + c - 1)), zero);
                const __m128i b2 = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p1 + c + 1)), zero);
                const __m128i c0 = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p2 + c - 1)), zero);
                const __m128i c1 = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p2 + c)), zero);
                const __m128i c2 = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p2 + c + 1)), zero);

                const __m128i gx16 = _mm_add_epi16(
                    _mm_add_epi16(_mm_sub_epi16(a2, a0), _mm_sub_epi16(c2, c0)),
                    _mm_slli_epi16(_mm_sub_epi16(b2, b0), 1));
                const __m128i gy16 = _mm_add_epi16(
                    _mm_add_epi16(_mm_sub_epi16(c0, a0), _mm_sub_epi16(c2, a2)),
                    _mm_slli_epi16(_mm_sub_epi16(c1, a1), 1));

                const __m128i gx_s = _mm_cmpgt_epi16(zero, gx16);
                const __m128i gy_s = _mm_cmpgt_epi16(zero, gy16);
                const __m128 gx_lo = _mm_cvtepi32_ps(_mm_unpacklo_epi16(gx16, gx_s));
                const __m128 gx_hi = _mm_cvtepi32_ps(_mm_unpackhi_epi16(gx16, gx_s));
                const __m128 gy_lo = _mm_cvtepi32_ps(_mm_unpacklo_epi16(gy16, gy_s));
                const __m128 gy_hi = _mm_cvtepi32_ps(_mm_unpackhi_epi16(gy16, gy_s));

                _mm_storeu_ps(dx_r + c, gx_lo);
                _mm_storeu_ps(dx_r + c + 4, gx_hi);
                _mm_storeu_ps(dy_r + c, gy_lo);
                _mm_storeu_ps(dy_r + c + 4, gy_hi);
                _mm_storeu_ps(mag_r + c, _mm_add_ps(_mm_mul_ps(gx_lo, gx_lo), _mm_mul_ps(gy_lo, gy_lo)));
                _mm_storeu_ps(mag_r + c + 4, _mm_add_ps(_mm_mul_ps(gx_hi, gx_hi), _mm_mul_ps(gy_hi, gy_hi)));
            }
#endif
            for (; c < cols - 1; ++c)
            {
                const float gx = static_cast<float>((p0[c + 1] - p0[c - 1]) + 2 * (p1[c + 1] - p1[c - 1]) + (p2[c + 1] - p2[c - 1]));
                const float gy = static_cast<float>((p2[c - 1] - p0[c - 1]) + 2 * (p2[c] - p0[c]) + (p2[c + 1] - p0[c + 1]));
                dx_r[c] = gx;
                dy_r[c] = gy;
                mag_r[c] = gx * gx + gy * gy;
            }

            // Right border (c = cols - 1, BORDER_REPLICATE)
            if (cols > 1)
            {
                const int cm1 = cols - 2;
                const int cl = cols - 1;
                const float gx = static_cast<float>((p0[cl] - p0[cm1]) + 2 * (p1[cl] - p1[cm1]) + (p2[cl] - p2[cm1]));
                const float gy = static_cast<float>((p2[cm1] - p0[cm1]) + 2 * (p2[cl] - p0[cl]) + (p2[cl] - p0[cl]));
                dx_r[cl] = gx;
                dy_r[cl] = gy;
                mag_r[cl] = gx * gx + gy * gy;
            }
        }

#ifdef _OPENMP
        if (rows >= 256 && omp_get_max_threads() > 1)
        {
            const int nt = std::min(omp_get_max_threads(), rows / 64);
            #pragma omp parallel num_threads(nt)
            {
                const int tid = omp_get_thread_num();
                const int r0 = (rows * tid) / nt;
                const int r1 = (rows * (tid + 1)) / nt;
                phase(sobel_dx.rowRange(r0, r1), sobel_dy.rowRange(r0, r1), sobel_ag.rowRange(r0, r1), true);
            }
        }
        else
#endif
        {
            phase(sobel_dx, sobel_dy, sobel_ag, true);
        }
        hysteresisGradient(magnitude, angle, sobel_ag, threshold * threshold, &buffers.quantized_unfiltered);
        angle_ori = sobel_ag;

    }else{

        magnitude.create(src.size(), CV_32F);

        // Allocate temporary buffers
        Size size = src.size();
        Mat &sobel_3dx = buffers.sobel_3dx; // per-channel horizontal derivative
        Mat &sobel_3dy = buffers.sobel_3dy; // per-channel vertical derivative
        Mat &sobel_dx = buffers.sobel_dx; // maximum horizontal derivative
        Mat &sobel_dy = buffers.sobel_dy; // maximum vertical derivative
        Mat &sobel_ag = buffers.sobel_ag;
        sobel_dx.create(size, CV_32F);
        sobel_dy.create(size, CV_32F);

        Sobel(smoothed, sobel_3dx, CV_16S, 1, 0, 3, 1.0, 0.0, BORDER_REPLICATE);
        Sobel(smoothed, sobel_3dy, CV_16S, 0, 1, 3, 1.0, 0.0, BORDER_REPLICATE);

        short *ptrx = (short *)sobel_3dx.data;
        short *ptry = (short *)sobel_3dy.data;
        float *ptr0x = (float *)sobel_dx.data;
        float *ptr0y = (float *)sobel_dy.data;
        float *ptrmg = (float *)magnitude.data;

        const int length1 = static_cast<const int>(sobel_3dx.step1());
        const int length2 = static_cast<const int>(sobel_3dy.step1());
        const int length3 = static_cast<const int>(sobel_dx.step1());
        const int length4 = static_cast<const int>(sobel_dy.step1());
        const int length5 = static_cast<const int>(magnitude.step1());
        const int length0 = sobel_3dy.cols * 3;

        for (int r = 0; r < sobel_3dy.rows; ++r)
        {
            int ind = 0;

            for (int i = 0; i < length0; i += 3)
            {
                // Use the gradient orientation of the channel whose magnitude is largest
                int mag1 = ptrx[i + 0] * ptrx[i + 0] + ptry[i + 0] * ptry[i + 0];
                int mag2 = ptrx[i + 1] * ptrx[i + 1] + ptry[i + 1] * ptry[i + 1];
                int mag3 = ptrx[i + 2] * ptrx[i + 2] + ptry[i + 2] * ptry[i + 2];

                if (mag1 >= mag2 && mag1 >= mag3)
                {
                    ptr0x[ind] = ptrx[i];
                    ptr0y[ind] = ptry[i];
                    ptrmg[ind] = (float)mag1;
                }
                else if (mag2 >= mag1 && mag2 >= mag3)
                {
                    ptr0x[ind] = ptrx[i + 1];
                    ptr0y[ind] = ptry[i + 1];
                    ptrmg[ind] = (float)mag2;
                }
                else
                {
                    ptr0x[ind] = ptrx[i + 2];
                    ptr0y[ind] = ptry[i + 2];
                    ptrmg[ind] = (float)mag3;
                }
                ++ind;
            }
            ptrx += length1;
            ptry += length2;
            ptr0x += length3;
            ptr0y += length4;
            ptrmg += length5;
        }

        // Calculate the final gradient orientations
        phase(sobel_dx, sobel_dy, sobel_ag, true);
        hysteresisGradient(magnitude, angle, sobel_ag, threshold * threshold, &buffers.quantized_unfiltered);
        angle_ori = sobel_ag;
    }


}

ColorGradientPyramid::ColorGradientPyramid(const Mat &_src, const Mat &_mask,
                                           float _weak_threshold, size_t _num_features,
                                           float _strong_threshold)
    : src(_src),
      mask(_mask),
      pyramid_level(0),
      weak_threshold(_weak_threshold),
      num_features(_num_features),
      strong_threshold(_strong_threshold)
{
    update();
}

void ColorGradientPyramid::update()
{
    quantizedOrientations(src, magnitude, angle, angle_ori, weak_threshold);
}

void ColorGradientPyramid::pyrDown()
{
    // Some parameters need to be adjusted
    num_features /= 2; /// @todo Why not 4?
    ++pyramid_level;

    // Downsample the current inputs
    Size size(src.cols / 2, src.rows / 2);
    Mat next_src;
    cv::pyrDown(src, next_src, size);
    src = next_src;

    if (!mask.empty())
    {
        Mat next_mask;
        resize(mask, next_mask, size, 0.0, 0.0, INTER_NEAREST);
        mask = next_mask;
    }

    update();
}

void ColorGradientPyramid::quantize(Mat &dst) const
{
    dst.create(angle.size(), CV_8U);
    dst.setTo(0); // masked copy must clear pixels left by the previous frame
    angle.copyTo(dst, mask);
}

bool ColorGradientPyramid::extractTemplate(Template &templ) const
{
    // Want features on the border to distinguish from background
    Mat local_mask;
    if (!mask.empty())
    {
        erode(mask, local_mask, Mat(), Point(-1, -1), 1, BORDER_REPLICATE);
//        subtract(mask, local_mask, local_mask);
    }

    std::vector<Candidate> candidates;
    bool no_mask = local_mask.empty();
    float threshold_sq = strong_threshold * strong_threshold;

    int nms_kernel_size = 5;
    cv::Mat magnitude_valid = cv::Mat(magnitude.size(), CV_8UC1, cv::Scalar(255));

    for (int r = 0+nms_kernel_size/2; r < magnitude.rows-nms_kernel_size/2; ++r)
    {
        const uchar *mask_r = no_mask ? NULL : local_mask.ptr<uchar>(r);

        for (int c = 0+nms_kernel_size/2; c < magnitude.cols-nms_kernel_size/2; ++c)
        {
            if (no_mask || mask_r[c])
            {
                float score = 0;
                if(magnitude_valid.at<uchar>(r, c)>0){
                    score = magnitude.at<float>(r, c);
                    bool is_max = true;
                    for(int r_offset = -nms_kernel_size/2; r_offset <= nms_kernel_size/2; r_offset++){
                        for(int c_offset = -nms_kernel_size/2; c_offset <= nms_kernel_size/2; c_offset++){
                            if(r_offset == 0 && c_offset == 0) continue;

                            if(score < magnitude.at<float>(r+r_offset, c+c_offset)){
                                score = 0;
                                is_max = false;
                                break;
                            }
                        }
                        if(!is_max) break;
                    }

                    if(is_max){
                        for(int r_offset = -nms_kernel_size/2; r_offset <= nms_kernel_size/2; r_offset++){
                            for(int c_offset = -nms_kernel_size/2; c_offset <= nms_kernel_size/2; c_offset++){
                                if(r_offset == 0 && c_offset == 0) continue;
                                magnitude_valid.at<uchar>(r+r_offset, c+c_offset) = 0;
                            }
                        }
                    }
                }

                if (score > threshold_sq && angle.at<uchar>(r, c) > 0)
                {
                    candidates.push_back(Candidate(c, r, getLabel(angle.at<uchar>(r, c)), score));
                    candidates.back().f.theta = angle_ori.at<float>(r, c);
                }
            }
        }
    }
    // We require a certain number of features
    if (candidates.size() < num_features){
        if(candidates.size() <= 4) {
            std::cout << "too few features, abort" << std::endl;
            return false;
        }
        std::cout << "have no enough features, exaustive mode" << std::endl;
    }

    // NOTE: Stable sort to agree with old code, which used std::list::sort()
    std::stable_sort(candidates.begin(), candidates.end());

    // Use heuristic based on surplus of candidates in narrow outline for initial distance threshold
    float distance = static_cast<float>(candidates.size() / num_features + 1);

    // selectScatteredFeatures always return true
    if (!selectScatteredFeatures(candidates, templ.features, num_features, distance))
    {
        return false;
    }

    // Size determined externally, needs to match templates for other modalities
    templ.width = -1;
    templ.height = -1;
    templ.pyramid_level = pyramid_level;

    return true;
}

ColorGradient::ColorGradient()
    : weak_threshold(30.0f),
      num_features(63),
      strong_threshold(60.0f)
{
}

ColorGradient::ColorGradient(float _weak_threshold, size_t _num_features, float _strong_threshold)
    : weak_threshold(_weak_threshold),
      num_features(_num_features),
      strong_threshold(_strong_threshold)
{
}

static const char CG_NAME[] = "ColorGradient";

std::string ColorGradient::name() const
{
    return CG_NAME;
}

void ColorGradient::read(const FileNode &fn)
{
    String type = fn["type"];
    CV_Assert(type == CG_NAME);

    weak_threshold = fn["weak_threshold"];
    num_features = int(fn["num_features"]);
    strong_threshold = fn["strong_threshold"];
}

void ColorGradient::write(FileStorage &fs) const
{
    fs << "type" << CG_NAME;
    fs << "weak_threshold" << weak_threshold;
    fs << "num_features" << int(num_features);
    fs << "strong_threshold" << strong_threshold;
}
/****************************************************************************************\
*                                                                 Response maps                                                                                    *
\****************************************************************************************/

static void orUnaligned8u(const uchar *src, const int src_stride,
                          uchar *dst, const int dst_stride,
                          const int width, const int height)
{
    for (int r = 0; r < height; ++r)
    {
        int c = 0;

        // not aligned, which will happen because we move 1 bytes a time for spreading
        while (c < width && reinterpret_cast<unsigned long long>(src + c) % 16 != 0) {
            dst[c] |= src[c];
            c++;
        }

        // avoid out of bound when can't divid
        // note: can't use c<width !!!
        for (; c <= width-mipp::N<uint8_t>(); c+=mipp::N<uint8_t>()){
            mipp::Reg<uint8_t> src_v((uint8_t*)src + c);
            mipp::Reg<uint8_t> dst_v((uint8_t*)dst + c);

            mipp::Reg<uint8_t> res_v = mipp::orb(src_v, dst_v);
            res_v.store((uint8_t*)dst + c);
        }

        for(; c<width; c++)
            dst[c] |= src[c];

        // Advance to next row
        src += src_stride;
        dst += dst_stride;
    }
}

static void spread(const Mat &src, Mat &dst, int T)
{
    // Allocate and zero-initialize spread (OR'ed) image
    dst = Mat::zeros(src.size(), CV_8U);

    // Fill in spread gradient image (section 2.3)
    for (int r = 0; r < std::min(T, src.rows); ++r)
    {
        for (int c = 0; c < std::min(T, src.cols); ++c)
        {
            orUnaligned8u(&src.at<unsigned char>(r, c), static_cast<const int>(src.step1()), dst.ptr(),
                          static_cast<const int>(dst.step1()), src.cols - c, src.rows - r);
        }
    }
}

static const unsigned char LUT3 = 3;
// 1,2-->0 3-->LUT3
CV_DECL_ALIGNED(16)
static const unsigned char SIMILARITY_LUT[256] = {0, 4, LUT3, 4, 0, 4, LUT3, 4, 0, 4, LUT3, 4, 0, 4, LUT3, 4, 0, 0, 0, 0, 0, 0, 0, 0, LUT3, LUT3, LUT3, LUT3, LUT3, LUT3, LUT3, LUT3, 0, LUT3, 4, 4, LUT3, LUT3, 4, 4, 0, LUT3, 4, 4, LUT3, LUT3, 4, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, LUT3, LUT3, 4, 4, 4, 4, LUT3, LUT3, LUT3, LUT3, 4, 4, 4, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, LUT3, LUT3, LUT3, LUT3, 4, 4, 4, 4, 4, 4, 4, 4, 0, LUT3, 0, LUT3, 0, LUT3, 0, LUT3, 0, LUT3, 0, LUT3, 0, LUT3, 0, LUT3, 0, 0, 0, 0, 0, 0, 0, 0, LUT3, LUT3, LUT3, LUT3, LUT3, LUT3, LUT3, LUT3, 0, 4, LUT3, 4, 0, 4, LUT3, 4, 0, 4, LUT3, 4, 0, 4, LUT3, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, LUT3, 4, 4, LUT3, LUT3, 4, 4, 0, LUT3, 4, 4, LUT3, LUT3, 4, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, LUT3, LUT3, 4, 4, 4, 4, LUT3, LUT3, LUT3, LUT3, 4, 4, 4, 4, 0, LUT3, 0, LUT3, 0, LUT3, 0, LUT3, 0, LUT3, 0, LUT3, 0, LUT3, 0, LUT3, 0, 0, 0, 0, LUT3, LUT3, LUT3, LUT3, 4, 4, 4, 4, 4, 4, 4, 4};

static void computeResponseMaps(const Mat &src, std::vector<Mat> &response_maps,
                                Mat *low_workspace = nullptr, Mat *high_workspace = nullptr)
{
    CV_Assert((src.rows * src.cols) % 16 == 0);

    // Allocate response maps
    response_maps.resize(8);
    for (int i = 0; i < 8; ++i)
        response_maps[i].create(src.size(), CV_8U);

    Mat low_local, high_local;
    Mat &lsb4 = low_workspace ? *low_workspace : low_local;
    Mat &msb4 = high_workspace ? *high_workspace : high_local;
    lsb4.create(src.size(), CV_8U);
    msb4.create(src.size(), CV_8U);

    for (int r = 0; r < src.rows; ++r)
    {
        const uchar *src_r = src.ptr(r);
        uchar *lsb4_r = lsb4.ptr(r);
        uchar *msb4_r = msb4.ptr(r);

        for (int c = 0; c < src.cols; ++c)
        {
            // Least significant 4 bits of spread image pixel
            lsb4_r[c] = src_r[c] & 15;
            // Most significant 4 bits, right-shifted to be in [0, 16)
            msb4_r[c] = (src_r[c] & 240) >> 4;
        }
    }

    {
        uchar *lsb4_data = lsb4.ptr<uchar>();
        uchar *msb4_data = msb4.ptr<uchar>();

        bool no_max = true;
        bool no_shuff = true;

#ifdef has_max_int8_t
        no_max = false;
#endif

#ifdef has_shuff_int8_t
        no_shuff = false;
#endif
        // LUT is designed for 128 bits SIMD, so quite triky for others

        // For each of the 8 quantized orientations...
        for (int ori = 0; ori < 8; ++ori){
            uchar *map_data = response_maps[ori].ptr<uchar>();
            const uchar *lut_low = SIMILARITY_LUT + 32 * ori;

            if(mipp::N<uint8_t>() == 1 || no_max || no_shuff){ // no SIMD
                for (int i = 0; i < src.rows * src.cols; ++i)
                    map_data[i] = std::max(lut_low[lsb4_data[i]], lut_low[msb4_data[i] + 16]);
            }
            else if(mipp::N<uint8_t>() == 16){ // 128 SIMD, no add base

                const uchar *lut_low = SIMILARITY_LUT + 32 * ori;
                mipp::Reg<uint8_t> lut_low_v((uint8_t*)lut_low);
                mipp::Reg<uint8_t> lut_high_v((uint8_t*)lut_low + 16);

                for (int i = 0; i < src.rows * src.cols; i += mipp::N<uint8_t>()){
                    mipp::Reg<uint8_t> low_mask((uint8_t*)lsb4_data + i);
                    mipp::Reg<uint8_t> high_mask((uint8_t*)msb4_data + i);

                    mipp::Reg<uint8_t> low_res = mipp::shuff(lut_low_v, low_mask);
                    mipp::Reg<uint8_t> high_res = mipp::shuff(lut_high_v, high_mask);

                    mipp::Reg<uint8_t> result = mipp::max(low_res, high_res);
                    result.store((uint8_t*)map_data + i);
                }
            }
            else if(mipp::N<uint8_t>() == 16 || mipp::N<uint8_t>() == 32
                    || mipp::N<uint8_t>() == 64){ //128 256 512 SIMD
                CV_Assert((src.rows * src.cols) % mipp::N<uint8_t>() == 0);

                uint8_t lut_temp[mipp::N<uint8_t>()] = {0};

                for(int slice=0; slice<mipp::N<uint8_t>()/16; slice++){
                    std::copy_n(lut_low, 16, lut_temp+slice*16);
                }
                mipp::Reg<uint8_t> lut_low_v(lut_temp);

                uint8_t base_add_array[mipp::N<uint8_t>()] = {0};
                for(uint8_t slice=0; slice<mipp::N<uint8_t>(); slice+=16){
                    std::copy_n(lut_low+16, 16, lut_temp+slice);
                    std::fill_n(base_add_array+slice, 16, slice);
                }
                mipp::Reg<uint8_t> base_add(base_add_array);
                mipp::Reg<uint8_t> lut_high_v(lut_temp);

                for (int i = 0; i < src.rows * src.cols; i += mipp::N<uint8_t>()){
                    mipp::Reg<uint8_t> mask_low_v((uint8_t*)lsb4_data+i);
                    mipp::Reg<uint8_t> mask_high_v((uint8_t*)msb4_data+i);

                    mask_low_v += base_add;
                    mask_high_v += base_add;

                    mipp::Reg<uint8_t> shuff_low_result = mipp::shuff(lut_low_v, mask_low_v);
                    mipp::Reg<uint8_t> shuff_high_result = mipp::shuff(lut_high_v, mask_high_v);

                    mipp::Reg<uint8_t> result = mipp::max(shuff_low_result, shuff_high_result);
                    result.store((uint8_t*)map_data + i);
                }
            }
            else{
                for (int i = 0; i < src.rows * src.cols; ++i)
                    map_data[i] = std::max(lut_low[lsb4_data[i]], lut_low[msb4_data[i] + 16]);
            }
        }


    }
}

static void linearize(const Mat &response_map, Mat &linearized, int T)
{
    CV_Assert(response_map.rows % T == 0);
    CV_Assert(response_map.cols % T == 0);

    // linearized has T^2 rows, where each row is a linear memory
    int mem_width = response_map.cols / T;
    int mem_height = response_map.rows / T;
    linearized.create(T * T, mem_width * mem_height, CV_8U);

    // Outer two for loops iterate over top-left T^2 starting pixels
    int index = 0;
    for (int r_start = 0; r_start < T; ++r_start)
    {
        for (int c_start = 0; c_start < T; ++c_start)
        {
            uchar *memory = linearized.ptr(index);
            ++index;

            // Inner two loops copy every T-th pixel into the linear memory
            for (int r = r_start; r < response_map.rows; r += T)
            {
                const uchar *response_data = response_map.ptr(r);
                for (int c = c_start; c < response_map.cols; c += T)
                    *memory++ = response_data[c];
            }
        }
    }
}
/****************************************************************************************\
*                                                             Linearized similarities                                                                    *
\****************************************************************************************/

static inline const unsigned char *accessLinearMemory(const std::vector<Mat> &linear_memories,
                                                      const Feature &f, int T, int W)
{
    // Retrieve the TxT grid of linear memories associated with the feature label
    const Mat &memory_grid = linear_memories[f.label];
    CV_DbgAssert(memory_grid.rows == T * T);
    CV_DbgAssert(f.x >= 0);
    CV_DbgAssert(f.y >= 0);
    int grid_x, grid_y, lm_x, lm_y;
    if ((T & (T - 1)) == 0)
    {
        const int mask = T - 1;
        grid_x = f.x & mask;
        grid_y = f.y & mask;
        if (T == 4) { lm_x = f.x >> 2; lm_y = f.y >> 2; }
        else if (T == 8) { lm_x = f.x >> 3; lm_y = f.y >> 3; }
        else { lm_x = f.x / T; lm_y = f.y / T; }
    }
    else
    {
        grid_x = f.x % T;
        grid_y = f.y % T;
        lm_x = f.x / T;
        lm_y = f.y / T;
    }
    const int grid_index = grid_y * T + grid_x;
    CV_DbgAssert(grid_index >= 0);
    CV_DbgAssert(grid_index < memory_grid.rows);
    const unsigned char *memory = memory_grid.ptr(grid_index);
    const int lm_index = lm_y * W + lm_x;
    CV_DbgAssert(lm_index >= 0);
    CV_DbgAssert(lm_index < memory_grid.cols);
    return memory + lm_index;
}

static void similarity(const std::vector<Mat> &linear_memories, const Template &templ,
                       Mat &dst, Size size, int T)
{
    // we only have one modality, so 8192*2, due to mipp, back to 8192
    CV_Assert(templ.features.size() < 8192);

    // Decimate input image size by factor of T
    int W = size.width / T;
    int H = size.height / T;

    // Feature dimensions, decimated by factor T and rounded up
    int wf = (templ.width - 1) / T + 1;
    int hf = (templ.height - 1) / T + 1;

    // Span is the range over which we can shift the template around the input image
    int span_x = W - wf;
    int span_y = H - hf;

    int template_positions = span_y * W + span_x + 1; // why add 1?

    dst.create(H, W, CV_16U);
    dst.setTo(0);
    short *dst_ptr = dst.ptr<short>();
    mipp::Reg<uint8_t> zero_v(uint8_t(0));

    for (int i = 0; i < (int)templ.features.size(); ++i)
    {

        Feature f = templ.features[i];

        if (f.x < 0 || f.x >= size.width || f.y < 0 || f.y >= size.height)
            continue;
        const uchar *lm_ptr = accessLinearMemory(linear_memories, f, T, W);

        int j = 0;

        // *2 to avoid int8 read out of range
        for(; j <= template_positions -mipp::N<int16_t>()*2; j+=mipp::N<int16_t>()){
            mipp::Reg<uint8_t> src8_v((uint8_t*)lm_ptr + j);

            // uchar to short, once for N bytes
            mipp::Reg<int16_t> src16_v(mipp::interleavelo(src8_v, zero_v).r);

            mipp::Reg<int16_t> dst_v((int16_t*)dst_ptr + j);

            mipp::Reg<int16_t> res_v = src16_v + dst_v;
            res_v.store((int16_t*)dst_ptr + j);
        }

        for(; j<template_positions; j++)
            dst_ptr[j] += short(lm_ptr[j]);
    }
}

static void similarityLocal(const std::vector<Mat> &linear_memories, const Template &templ,
                            Mat &dst, Size size, int T, Point center)
{
    CV_Assert(templ.features.size() < 8192);

    int W = size.width / T;
    dst.create(16, 16, CV_16U);
    dst.setTo(0);

    int offset_x = (center.x / T - 8) * T;
    int offset_y = (center.y / T - 8) * T;
    mipp::Reg<uint8_t> zero_v = uint8_t(0);

    for (int i = 0; i < (int)templ.features.size(); ++i)
    {
        Feature f = templ.features[i];
        f.x += offset_x;
        f.y += offset_y;
        // Discard feature if out of bounds, possibly due to applying the offset
        if (f.x < 0 || f.y < 0 || f.x >= size.width || f.y >= size.height)
            continue;

        const uchar *lm_ptr = accessLinearMemory(linear_memories, f, T, W);
        {
            short *dst_ptr = dst.ptr<short>();

            if(mipp::N<uint8_t>() > 32){ //512 bits SIMD
                for (int row = 0; row < 16; row += mipp::N<int16_t>()/16){
                    mipp::Reg<int16_t> dst_v((int16_t*)dst_ptr);

                    // load lm_ptr, 16 bytes once, for half
                    uint8_t local_v[mipp::N<uint8_t>()] = {0};
                    for(int slice=0; slice<mipp::N<uint8_t>()/16/2; slice++){
                        std::copy_n(lm_ptr, 16, &local_v[16*slice]);
                        lm_ptr += W;
                    }
                    mipp::Reg<uint8_t> src8_v(local_v);
                    // uchar to short, once for N bytes
                    mipp::Reg<int16_t> src16_v(mipp::interleavelo(src8_v, zero_v).r);

                    mipp::Reg<int16_t> res_v = src16_v + dst_v;
                    res_v.store((int16_t*)dst_ptr);

                    dst_ptr += mipp::N<int16_t>();
                }
            }else{ // 256 128 or no SIMD
                for (int row = 0; row < 16; ++row){
                    for(int col=0; col<16; col+=mipp::N<int16_t>()){
                        mipp::Reg<uint8_t> src8_v((uint8_t*)lm_ptr + col);

                        // uchar to short, once for N bytes
                        mipp::Reg<int16_t> src16_v(mipp::interleavelo(src8_v, zero_v).r);

                        mipp::Reg<int16_t> dst_v((int16_t*)dst_ptr + col);
                        mipp::Reg<int16_t> res_v = src16_v + dst_v;
                        res_v.store((int16_t*)dst_ptr + col);
                    }
                    dst_ptr += 16;
                    lm_ptr += W;
                }
            }
        }
    }
}

static void similarity_64(const std::vector<Mat> &linear_memories, const Template &templ,
                          Mat &dst, Size size, int T)
{
    // 63 features or less is a special case because the max similarity per-feature is 4.
    // 255/4 = 63, so up to that many we can add up similarities in 8 bits without worrying
    // about overflow. Therefore here we use _mm_add_epi8 as the workhorse, whereas a more
    // general function would use _mm_add_epi16.
    CV_Assert(templ.features.size() < 64);
    /// @todo Handle more than 255/MAX_RESPONSE features!!

    // Decimate input image size by factor of T
    int W = size.width / T;
    int H = size.height / T;

    // Feature dimensions, decimated by factor T and rounded up
    int wf = (templ.width - 1) / T + 1;
    int hf = (templ.height - 1) / T + 1;

    // Span is the range over which we can shift the template around the input image
    int span_x = W - wf;
    int span_y = H - hf;

    // Compute number of contiguous (in memory) pixels to check when sliding feature over
    // image. This allows template to wrap around left/right border incorrectly, so any
    // wrapped template matches must be filtered out!
    int template_positions = span_y * W + span_x + 1; // why add 1?
    //int template_positions = (span_y - 1) * W + span_x; // More correct?

    /// @todo In old code, dst is buffer of size m_U. Could make it something like
    /// (span_x)x(span_y) instead?
    dst.create(H, W, CV_8U);
    dst.setTo(0);
    uchar *dst_ptr = dst.ptr<uchar>();

    // Compute the similarity measure for this template by accumulating the contribution of
    // each feature
    for (int i = 0; i < (int)templ.features.size(); ++i)
    {
        // Add the linear memory at the appropriate offset computed from the location of
        // the feature in the template
        Feature f = templ.features[i];
        // Discard feature if out of bounds
        /// @todo Shouldn't actually see x or y < 0 here?
        if (f.x < 0 || f.x >= size.width || f.y < 0 || f.y >= size.height)
            continue;
        const uchar *lm_ptr = accessLinearMemory(linear_memories, f, T, W);

        // Now we do an aligned/unaligned add of dst_ptr and lm_ptr with template_positions elements
        int j = 0;

        for(; j <= template_positions -mipp::N<uint8_t>(); j+=mipp::N<uint8_t>()){
            mipp::Reg<uint8_t> src_v((uint8_t*)lm_ptr + j);
            mipp::Reg<uint8_t> dst_v((uint8_t*)dst_ptr + j);

            mipp::Reg<uint8_t> res_v = src_v + dst_v;
            res_v.store((uint8_t*)dst_ptr + j);
        }

        for(; j<template_positions; j++)
            dst_ptr[j] += lm_ptr[j];
    }
}

static void similarityLocal_64(const std::vector<Mat> &linear_memories, const Template &templ,
                               Mat &dst, Size size, int T, Point center)
{
    // Similar to whole-image similarity() above. This version takes a position 'center'
    // and computes the energy in the 16x16 patch centered on it.
    CV_Assert(templ.features.size() < 64);

    // Compute the similarity map in a 16x16 patch around center
    int W = size.width / T;
    dst.create(16, 16, CV_8U);
    dst.setTo(0);

    // Offset each feature point by the requested center. Further adjust to (-8,-8) from the
    // center to get the top-left corner of the 16x16 patch.
    // NOTE: We make the offsets multiples of T to agree with results of the original code.
    int offset_x = (center.x / T - 8) * T;
    int offset_y = (center.y / T - 8) * T;

    for (int i = 0; i < (int)templ.features.size(); ++i)
    {
        Feature f = templ.features[i];
        f.x += offset_x;
        f.y += offset_y;
        // Discard feature if out of bounds, possibly due to applying the offset
        if (f.x < 0 || f.y < 0 || f.x >= size.width || f.y >= size.height)
            continue;

        const uchar *lm_ptr = accessLinearMemory(linear_memories, f, T, W);

        {
            uchar *dst_ptr = dst.ptr<uchar>();

            if(mipp::N<uint8_t>() > 16){ // 256 or 512 bits SIMD
                for (int row = 0; row < 16; row += mipp::N<uint8_t>()/16){
                    mipp::Reg<uint8_t> dst_v((uint8_t*)dst_ptr);

                    // load lm_ptr, 16 bytes once
                    uint8_t local_v[mipp::N<uint8_t>()];
                    for(int slice=0; slice<mipp::N<uint8_t>()/16; slice++){
                        std::copy_n(lm_ptr, 16, &local_v[16*slice]);
                        lm_ptr += W;
                    }
                    mipp::Reg<uint8_t> src_v(local_v);

                    mipp::Reg<uint8_t> res_v = src_v + dst_v;
                    res_v.store((uint8_t*)dst_ptr);

                    dst_ptr += mipp::N<uint8_t>();
                }
            }else{ // 128 or no SIMD
                for (int row = 0; row < 16; ++row){
                    for(int col=0; col<16; col+=mipp::N<uint8_t>()){
                        mipp::Reg<uint8_t> src_v((uint8_t*)lm_ptr + col);
                        mipp::Reg<uint8_t> dst_v((uint8_t*)dst_ptr + col);
                        mipp::Reg<uint8_t> res_v = src_v + dst_v;
                        res_v.store((uint8_t*)dst_ptr + col);
                    }
                    dst_ptr += 16;
                    lm_ptr += W;
                }
            }
        }
    }
}

/****************************************************************************************\
*                                                             High-level Detector API                                                                    *
\****************************************************************************************/

struct CompiledLayer
{
    std::size_t begin = 0;
    std::size_t count = 0;
    int min_fx = 0;
    int min_fy = 0;
    int max_fx = -1;
    int max_fy = -1;
    bool all_non_negative = false;
};

struct CompiledClassCache
{
    const Detector *detector = nullptr;
    std::string class_id;
    const void *templates_vec = nullptr;
    const void *templates_data = nullptr;
    std::size_t templates_size = 0;
    int levels = 0;
    std::vector<Size> sizes;
    std::vector<int> T_at_level;
    std::vector<std::size_t> lm_steps;
    std::vector<CompiledLayer> layers; // [template_id * levels + level]
    // Packed uint32_t: top 3 bits = label [0..7], low 29 bits = byte offset in linear_memories[label].data
    std::vector<uint32_t> packed_features;
    bool valid = false;
};

#if defined(SBM_HAS_X86_SSE)
static void searchCoarseSSE(
    const std::vector<Mat>& linear_memories, const Template& templ,
    Size size, int T, float threshold,
    const std::string& class_id, int template_id,
    std::vector<Match>& candidates,
    std::vector<const unsigned char*>& streams,
    const CompiledLayer* compiled = nullptr,
    const uint32_t* packed_base = nullptr)
{
    const int total_features = static_cast<int>(templ.features.size());
    CV_Assert(total_features < 8192);
    if (total_features == 0) return;

    const unsigned min_raw = detail::minRawGreaterThan(total_features, threshold);
    const int W = size.width / T;
    const int H = size.height / T;
    const int wf = (templ.width - 1) / T + 1;
    const int hf = (templ.height - 1) / T + 1;
    const int span_x = W - wf;
    const int span_y = H - hf;
    const int template_positions = span_y * W + span_x + 1;
    if (template_positions <= 0) return;

    streams.clear();
    if (compiled != nullptr && packed_base != nullptr) {
        const unsigned char* lm_base[8];
        for (int ori = 0; ori < 8; ++ori) lm_base[ori] = linear_memories[ori].data;
        const uint32_t* p = packed_base + compiled->begin;
        const std::size_t n = compiled->count;
        streams.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
            const uint32_t v = p[i];
            streams[i] = lm_base[v >> 29] + (v & 0x1FFFFFFFu);
        }
    } else {
        streams.reserve(templ.features.size());
        for (const auto& f : templ.features) {
            if (f.x < 0 || f.x >= size.width || f.y < 0 || f.y >= size.height)
                continue;
            streams.push_back(accessLinearMemory(linear_memories, f, T, W));
        }
    }
    const std::size_t valid_count = streams.size();
    if (valid_count == 0 || valid_count * 4 < min_raw) return;

    const unsigned char* const* sptr = streams.data();
    const int offset = T / 2 + (T % 2 - 1);
    const short min_raw_m1_s = static_cast<short>(min_raw > 0 ? min_raw - 1 : -1);

    int j = 0;
#if defined(SBM_HAS_X86_AVX2)
    {
        const __m256i zero256 = _mm256_setzero_si256();
        const __m256i min_raw_m1_256 = _mm256_set1_epi16(min_raw_m1_s);
        for (; j <= template_positions - 32; j += 32) {
            __m256i low = zero256, high = zero256;
            bool pruned = false;
            if (valid_count < 64) {
                __m256i acc8 = zero256;
                for (std::size_t i = 0; i < valid_count; ++i) {
                    acc8 = _mm256_add_epi8(acc8, _mm256_loadu_si256(
                        reinterpret_cast<const __m256i*>(sptr[i] + j)));
                }
                low = _mm256_unpacklo_epi8(acc8, zero256);
                high = _mm256_unpackhi_epi8(acc8, zero256);
            } else {
                std::size_t i = 0;
                while (i < valid_count) {
                    const std::size_t batch = (valid_count - i < 63) ? (valid_count - i) : 63;
                    __m256i acc8 = zero256;
                    for (std::size_t k = 0; k < batch; ++k) {
                        acc8 = _mm256_add_epi8(acc8, _mm256_loadu_si256(
                            reinterpret_cast<const __m256i*>(sptr[i + k] + j)));
                    }
                    low = _mm256_add_epi16(low, _mm256_unpacklo_epi8(acc8, zero256));
                    high = _mm256_add_epi16(high, _mm256_unpackhi_epi8(acc8, zero256));
                    i += batch;
                    if (i < valid_count) {
                        const unsigned max_rem = static_cast<unsigned>((valid_count - i) * 4);
                        if (min_raw > max_rem) {
                            const unsigned cut = min_raw - max_rem;
                            if (cut <= 32767) {
                                const __m256i cut_m1 = _mm256_set1_epi16(static_cast<short>(cut - 1));
                                const __m256i alive = _mm256_or_si256(
                                    _mm256_cmpgt_epi16(low, cut_m1),
                                    _mm256_cmpgt_epi16(high, cut_m1));
                                if (_mm256_movemask_epi8(alive) == 0) {
                                    pruned = true;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            if (pruned) continue;
            const __m256i hits = _mm256_or_si256(
                _mm256_cmpgt_epi16(low, min_raw_m1_256),
                _mm256_cmpgt_epi16(high, min_raw_m1_256));
            if (_mm256_movemask_epi8(hits) != 0) {
                // Note: _mm256_unpacklo/hi_epi8 operates per 128-bit lane:
                // low[0..7] = bytes 0..7, high[0..7] = bytes 8..15,
                // low[8..15] = bytes 16..23, high[8..15] = bytes 24..31.
                alignas(32) unsigned short lo_vals[16], hi_vals[16];
                _mm256_store_si256(reinterpret_cast<__m256i*>(lo_vals), low);
                _mm256_store_si256(reinterpret_cast<__m256i*>(hi_vals), high);
                unsigned short ordered[32];
                for (int k = 0; k < 8; ++k) {
                    ordered[k]      = lo_vals[k];
                    ordered[k + 8]  = hi_vals[k];
                    ordered[k + 16] = lo_vals[k + 8];
                    ordered[k + 24] = hi_vals[k + 8];
                }
                for (int k = 0; k < 32; ++k) {
                    if (ordered[k] >= min_raw) {
                        const int pos = j + k;
                        const int r = pos / W;
                        const int c = pos - r * W;
                        const float score = detail::similarityScore(ordered[k], total_features);
                        candidates.emplace_back(c * T + offset, r * T + offset, score, class_id, template_id);
                    }
                }
            }
        }
    }
#endif
    const __m128i zero = _mm_setzero_si128();
    const __m128i min_raw_m1 = _mm_set1_epi16(min_raw_m1_s);
    for (; j <= template_positions - 16; j += 16) {
        __m128i low = zero, high = zero;
        bool pruned = false;
        if (valid_count < 64) {
            __m128i acc8 = zero;
            for (std::size_t i = 0; i < valid_count; ++i) {
                acc8 = _mm_add_epi8(acc8, _mm_loadu_si128(
                    reinterpret_cast<const __m128i*>(sptr[i] + j)));
            }
            low = _mm_unpacklo_epi8(acc8, zero);
            high = _mm_unpackhi_epi8(acc8, zero);
        } else {
            std::size_t i = 0;
            while (i < valid_count) {
                const std::size_t batch = (valid_count - i < 63) ? (valid_count - i) : 63;
                __m128i acc8 = zero;
                for (std::size_t k = 0; k < batch; ++k) {
                    acc8 = _mm_add_epi8(acc8, _mm_loadu_si128(
                        reinterpret_cast<const __m128i*>(sptr[i + k] + j)));
                }
                low = _mm_add_epi16(low, _mm_unpacklo_epi8(acc8, zero));
                high = _mm_add_epi16(high, _mm_unpackhi_epi8(acc8, zero));
                i += batch;
                if (i < valid_count) {
                    const unsigned max_rem = static_cast<unsigned>((valid_count - i) * 4);
                    if (min_raw > max_rem) {
                        const unsigned cut = min_raw - max_rem;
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
        const __m128i hits = _mm_or_si128(
            _mm_cmpgt_epi16(low, min_raw_m1),
            _mm_cmpgt_epi16(high, min_raw_m1));
        if (_mm_movemask_epi8(hits) != 0) {
            alignas(16) unsigned short values[16];
            _mm_store_si128(reinterpret_cast<__m128i*>(values), low);
            _mm_store_si128(reinterpret_cast<__m128i*>(values + 8), high);
            for (int k = 0; k < 16; ++k) {
                if (values[k] >= min_raw) {
                    const int pos = j + k;
                    const int r = pos / W;
                    const int c = pos - r * W;
                    const float score = detail::similarityScore(values[k], total_features);
                    candidates.emplace_back(c * T + offset, r * T + offset, score, class_id, template_id);
                }
            }
        }
    }
    for (; j < template_positions; ++j) {
        unsigned sum = 0;
        for (std::size_t i = 0; i < valid_count; ++i)
            sum += sptr[i][j];
        if (sum >= min_raw) {
            const int r = j / W;
            const int c = j - r * W;
            const float score = detail::similarityScore(sum, total_features);
            candidates.emplace_back(c * T + offset, r * T + offset, score, class_id, template_id);
        }
    }
}

static detail::LocalMaximum similarityLocalMaximum(
    const std::vector<Mat>& linear_memories, const Template& templ,
    Size size, int T, Point center, std::vector<const unsigned char*>& streams,
    unsigned min_raw_keep = 0,
    const CompiledLayer* compiled = nullptr,
    const uint32_t* packed_base = nullptr)
{
    const int W = size.width / T;
    const int gx = center.x / T - 8;
    const int gy = center.y / T - 8;
    const int offset_x = gx * T;
    const int offset_y = gy * T;
    streams.clear();
    const int base_lm_offset = gy * W + gx;
    if (compiled != nullptr && packed_base != nullptr && compiled->all_non_negative &&
        compiled->count == templ.features.size() &&
        offset_x + compiled->min_fx >= 0 && offset_y + compiled->min_fy >= 0 &&
        offset_x + compiled->max_fx < size.width && offset_y + compiled->max_fy < size.height) {
        const unsigned char* lm_base[8];
        for (int ori = 0; ori < 8; ++ori) lm_base[ori] = linear_memories[ori].data + base_lm_offset;
        const uint32_t* p = packed_base + compiled->begin;
        const std::size_t n = compiled->count;
        streams.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
            const uint32_t v = p[i];
            streams[i] = lm_base[v >> 29] + (v & 0x1FFFFFFFu);
        }
    } else if (T == 4 || T == 8) {
        streams.reserve(templ.features.size());
        const int mask = T - 1;
        const int shift = (T == 4) ? 2 : 3;
        const int min_fx = -offset_x;
        const int min_fy = -offset_y;
        const int max_fx = size.width - offset_x;
        const int max_fy = size.height - offset_y;
        for (const auto& f : templ.features) {
            if (f.x < min_fx || f.y < min_fy || f.x >= max_fx || f.y >= max_fy) continue;
            const int fx = f.x + offset_x;
            const int fy = f.y + offset_y;
            const int grid_index = ((fy & mask) << shift) | (fx & mask);
            const int lm_index = (fy >> shift) * W + (fx >> shift);
            streams.push_back(linear_memories[f.label].ptr(grid_index) + lm_index);
        }
    } else {
        streams.reserve(templ.features.size());
        for (const auto& original : templ.features) {
            Feature f = original;
            f.x += offset_x;
            f.y += offset_y;
            // Keep the original adjusted-coordinate check, including negative
            // source features and undersized-image clamping behavior.
            if (f.x < 0 || f.y < 0 || f.x >= size.width || f.y >= size.height) continue;
            streams.push_back(accessLinearMemory(linear_memories, f, T, W));
        }
    }
    return detail::localMaximum16x16(streams.data(), streams.size(), W,
                                   static_cast<int>(templ.features.size()), min_raw_keep);
}
#endif

struct SearchScratch
{
    Mat coarse_similarities, local_similarities;
    std::vector<Match> candidates;
    std::vector<const unsigned char*> local_streams;
    std::vector<uint64_t> grid_keys;
};

struct MatchWorkspace::Impl
{
    struct Level
    {
        Mat source, mask; // owned, downsampled inputs; level zero never retains the caller's Mats
        Mat magnitude, angle, angle_ori, quantized, spread_quantized, spread_scratch;
        GradientScratch gradient;
        std::vector<Mat> response_maps;
    };
    std::vector<Level> levels;
    std::vector<std::vector<std::vector<Mat>>> lm_pyramid;
    std::vector<Size> sizes;
    std::vector<SearchScratch> search_workers;
    CompiledClassCache compiled_cache;
};

MatchWorkspace::MatchWorkspace() : impl_(new Impl) {}
MatchWorkspace::~MatchWorkspace() = default;
MatchWorkspace::MatchWorkspace(MatchWorkspace&&) noexcept = default;
MatchWorkspace& MatchWorkspace::operator=(MatchWorkspace&&) noexcept = default;

Detector::Detector()
{
    this->modality = makePtr<ColorGradient>();
    pyramid_levels = 2;
    T_at_level.push_back(4);
    T_at_level.push_back(8);
}

Detector::Detector(std::vector<int> T)
{
    this->modality = makePtr<ColorGradient>();
    pyramid_levels = T.size();
    T_at_level = T;
}

Detector::Detector(int num_features, std::vector<int> T, float weak_thresh, float strong_threash)
{
    this->modality = makePtr<ColorGradient>(weak_thresh, num_features, strong_threash);
    pyramid_levels = T.size();
    T_at_level = T;
}

std::vector<Match> Detector::match(Mat source, float threshold,
                                   const std::vector<std::string> &class_ids, const Mat mask) const
{
    thread_local MatchWorkspace workspace;
    return match(source, threshold, workspace, MatchOptions(), nullptr, class_ids, mask);
}

std::vector<Match> Detector::match(Mat source, float threshold, MatchWorkspace &workspace,
                                   const MatchOptions &options, MatchTimings *timings,
                                   const std::vector<std::string> &class_ids, const Mat mask) const
{
    using Clock = std::chrono::steady_clock;
    const bool measure = timings != nullptr || options.log_timing;
    const auto start = measure ? Clock::now() : Clock::time_point();
    auto stamp = [&]() { return measure ? Clock::now() : Clock::time_point(); };
    auto milliseconds = [&](Clock::time_point from) {
        return measure ? std::chrono::duration<double, std::milli>(Clock::now()-from).count() : 0.0;
    };
    MatchTimings measured;
    CV_Assert(!source.empty() && source.depth() == CV_8U && (source.channels() == 1 || source.channels() == 3));
    CV_Assert(mask.empty() || (mask.type() == CV_8UC1 && mask.size() == source.size()));
    CV_Assert(pyramid_levels > 0 && T_at_level.size() == size_t(pyramid_levels));

    // A call-local state is essential for a real no-reuse comparison.
    MatchWorkspace::Impl local;
    if (options.reuse_buffers && !workspace.impl_) workspace.impl_.reset(new MatchWorkspace::Impl);
    MatchWorkspace::Impl &state = options.reuse_buffers ? *workspace.impl_ : local;
    state.levels.resize(pyramid_levels);
    state.lm_pyramid.resize(pyramid_levels);
    state.sizes.resize(pyramid_levels);
    static const detail::ResponseLUT response_lut(SIMILARITY_LUT);

    // Each level owns distinct destinations so pyrDown never overwrites its input.
    for (int l = 0; l < pyramid_levels; ++l)
    {
        auto &level = state.levels[l];
        const int T = T_at_level[l];
        const auto pyramid_start = stamp();
        if (l > 0)
        {
            const Mat &previous = l == 1 ? source : state.levels[l-1].source;
            const Size next_size(previous.cols/2, previous.rows/2);
            cv::pyrDown(previous, level.source, next_size);
            if (!mask.empty())
            {
                const Mat &previous_mask = l == 1 ? mask : state.levels[l-1].mask;
                resize(previous_mask, level.mask, next_size, 0.0, 0.0, INTER_NEAREST);
            }
            else level.mask.release();
        }
        measured.pyramid_ms += milliseconds(pyramid_start);
        const Mat &input = l == 0 ? source : level.source;
        const Mat &input_mask = l == 0 ? mask : level.mask;
        CV_Assert(T > 0 && input.cols % T == 0 && input.rows % T == 0);

        const auto gradient_start = stamp();
        if (input.channels() == 1)
            quantizedOrientationsGrayMatch(input, level.angle, modality->weak_threshold, level.gradient);
        else
            quantizedOrientations(input, level.magnitude, level.angle, level.angle_ori,
                                  modality->weak_threshold, &level.gradient);
        const Mat *quantized_for_spread = &level.angle;
        if (!input_mask.empty())
        {
            level.quantized.create(input.size(), CV_8U);
            level.quantized.setTo(0);
            level.angle.copyTo(level.quantized, input_mask);
            quantized_for_spread = &level.quantized;
        }
        measured.gradient_ms += milliseconds(gradient_start);

        const auto spread_start = stamp();
        if (options.separable_spread)
            detail::spreadSeparable(*quantized_for_spread, level.spread_quantized, level.spread_scratch, T);
        else
            spread(*quantized_for_spread, level.spread_quantized, T);
        measured.spread_ms += milliseconds(spread_start);

        state.lm_pyramid[l].resize(1);
        LinearMemories &memories = state.lm_pyramid[l][0];
        const auto response_start = stamp();
        if (options.fused_response)
            response_lut.linearize(level.spread_quantized, memories, T);
        else
        {
            computeResponseMaps(level.spread_quantized, level.response_maps,
                                &level.gradient.response_low, &level.gradient.response_high);
        }
        measured.response_ms += milliseconds(response_start);
        if (!options.fused_response)
        {
            const auto linearize_start = stamp();
            memories.resize(8);
            for (int ori = 0; ori < 8; ++ori) linearize(level.response_maps[ori], memories[ori], T);
            measured.linearize_ms += milliseconds(linearize_start);
        }
        state.sizes[l] = input.size();
    }

    measured.preprocess_ms = milliseconds(start);
    const auto search_start = stamp();
    std::vector<Match> matches;
    if (options.reuse_search_buffers)
    {
        int workers = 1;
#ifdef _OPENMP
        workers = omp_get_max_threads();
#endif
        state.search_workers.resize(workers);
    }

    if (class_ids.empty())
    {
        // Match all templates
        TemplatesMap::const_iterator it = class_templates.begin(), itend = class_templates.end();
        for (; it != itend; ++it)
            matchClass(state.lm_pyramid, state.sizes, threshold, matches, it->first, it->second, state, options);
    }
    else
    {
        // Match only templates for the requested class IDs
        for (int i = 0; i < (int)class_ids.size(); ++i)
        {
            TemplatesMap::const_iterator it = class_templates.find(class_ids[i]);
            if (it != class_templates.end())
                matchClass(state.lm_pyramid, state.sizes, threshold, matches, it->first, it->second, state, options);
        }
    }

    // Sort matches by similarity, and prune any duplicates introduced by pyramid refinement
    detail::consolidateMatches(matches);

    measured.search_ms = milliseconds(search_start);
    // Include transient buffer destruction in total_ms, just as an external
    // caller timing the no-reuse overload would. Search excludes this cleanup.
    if (!options.reuse_buffers) local = MatchWorkspace::Impl();
    measured.total_ms = milliseconds(start);
    if (timings) *timings = measured;
    if (options.log_timing)
        std::cout << "construct response map: " << measured.preprocess_ms << " ms\n"
                  << "templ match: " << measured.search_ms << " ms\n";

    return matches;
}

// Used to filter out weak matches
struct MatchPredicate
{
    MatchPredicate(float _threshold) : threshold(_threshold) {}
    bool operator()(const Match &m) { return m.similarity < threshold; }
    float threshold;
};

template<class Pixel>
static void collectCandidates(const Mat &similarities, int num_features, float threshold,
                              int T, const std::string &class_id, int template_id,
                              std::vector<Match> &candidates)
{
    for (int r = 0; r < similarities.rows; ++r)
    {
        const Pixel *row = similarities.ptr<Pixel>(r);
        for (int c = 0; c < similarities.cols; ++c)
        {
            const int raw_score = row[c];
            const float score = (raw_score * 100.f) / (4 * num_features);
            if (score > threshold)
            {
                const int offset = T / 2 + (T % 2 - 1);
                candidates.emplace_back(c*T+offset, r*T+offset, score, class_id, template_id);
            }
        }
    }
}

template<class Pixel>
static detail::LocalMaximum floatLocalMaximum(const Mat &map, int num_features)
{
    detail::LocalMaximum best;
    for (int r = 0; r < map.rows; ++r)
    {
        const Pixel *row = map.ptr<Pixel>(r);
        for (int c = 0; c < map.cols; ++c)
        {
            const int raw = row[c];
            const float score = (raw * 100.f) / (4 * num_features);
            if (score > best.score) best = {static_cast<unsigned>(raw), score, r, c};
        }
    }
    return best;
}

void Detector::matchClass(const LinearMemoryPyramid &lm_pyramid,
                          const std::vector<Size> &sizes,
                          float threshold, std::vector<Match> &matches,
                          const std::string &class_id,
                          const std::vector<TemplatePyramid> &template_pyramids) const
{
    MatchWorkspace workspace;
    MatchOptions options;
    int workers = 1;
#ifdef _OPENMP
    workers = omp_get_max_threads();
#endif
    workspace.impl_->search_workers.resize(workers);
    matchClass(lm_pyramid, sizes, threshold, matches, class_id, template_pyramids,
               *workspace.impl_, options);
}

void Detector::matchClass(const LinearMemoryPyramid &lm_pyramid,
                          const std::vector<Size> &sizes,
                          float threshold, std::vector<Match> &matches,
                          const std::string &class_id,
                          const std::vector<TemplatePyramid> &template_pyramids,
                          MatchWorkspace::Impl &workspace, const MatchOptions &options) const
{
#if defined(SBM_HAS_X86_SSE)
    const CompiledClassCache *compiled_cache = nullptr;
    if (options.reuse_search_buffers && options.fused_local_search && !template_pyramids.empty())
    {
        CompiledClassCache &cache = workspace.compiled_cache;
        bool steps_ok = (static_cast<int>(lm_pyramid.size()) == pyramid_levels);
        std::vector<std::size_t> cur_steps(pyramid_levels, 0);
        for (int l = 0; l < pyramid_levels && steps_ok; ++l)
        {
            if (lm_pyramid[l].empty() || lm_pyramid[l][0].size() != 8) { steps_ok = false; break; }
            const std::size_t step0 = lm_pyramid[l][0][0].step1();
            for (int ori = 1; ori < 8; ++ori)
            {
                if (lm_pyramid[l][0][ori].step1() != step0) { steps_ok = false; break; }
            }
            const std::size_t total_bytes = step0 * static_cast<std::size_t>(T_at_level[l]) * static_cast<std::size_t>(T_at_level[l]);
            if (total_bytes >= (std::size_t(1) << 29)) { steps_ok = false; break; }
            cur_steps[l] = step0;
        }
        if (steps_ok)
        {
            const bool hit = cache.valid &&
                cache.detector == this &&
                cache.class_id == class_id &&
                cache.templates_vec == static_cast<const void*>(&template_pyramids) &&
                cache.templates_data == static_cast<const void*>(template_pyramids.data()) &&
                cache.templates_size == template_pyramids.size() &&
                cache.levels == pyramid_levels &&
                cache.sizes == sizes &&
                cache.T_at_level == T_at_level &&
                cache.lm_steps == cur_steps;
            if (!hit)
            {
                cache.valid = false;
                cache.detector = this;
                cache.class_id = class_id;
                cache.templates_vec = static_cast<const void*>(&template_pyramids);
                cache.templates_data = static_cast<const void*>(template_pyramids.data());
                cache.templates_size = template_pyramids.size();
                cache.levels = pyramid_levels;
                cache.sizes = sizes;
                cache.T_at_level = T_at_level;
                cache.lm_steps = cur_steps;

                const std::size_t n_templates = template_pyramids.size();
                cache.layers.assign(n_templates * static_cast<std::size_t>(pyramid_levels), CompiledLayer());
                std::size_t total_feats = 0;
                for (std::size_t tid = 0; tid < n_templates; ++tid)
                    for (int l = 0; l < pyramid_levels && l < static_cast<int>(template_pyramids[tid].size()); ++l)
                        total_feats += template_pyramids[tid][l].features.size();
                cache.packed_features.clear();
                cache.packed_features.reserve(total_feats);

                for (std::size_t tid = 0; tid < n_templates; ++tid)
                {
                    const TemplatePyramid &tp = template_pyramids[tid];
                    for (int l = 0; l < pyramid_levels && l < static_cast<int>(tp.size()); ++l)
                    {
                        const Template &templ = tp[l];
                        CompiledLayer &cl = cache.layers[tid * static_cast<std::size_t>(pyramid_levels) + static_cast<std::size_t>(l)];
                        cl.begin = cache.packed_features.size();
                        cl.all_non_negative = true;
                        int min_x = std::numeric_limits<int>::max();
                        int min_y = std::numeric_limits<int>::max();
                        int max_x = std::numeric_limits<int>::min();
                        int max_y = std::numeric_limits<int>::min();
                        const int T = T_at_level[l];
                        const int W = sizes[l].width / T;
                        const std::size_t lm_step = cur_steps[l];
                        for (const auto &f : templ.features)
                        {
                            if (f.x < 0 || f.y < 0)
                            {
                                cl.all_non_negative = false;
                                continue;
                            }
                            if (f.x >= sizes[l].width || f.y >= sizes[l].height)
                                continue;
                            if (f.x < min_x) min_x = f.x;
                            if (f.y < min_y) min_y = f.y;
                            if (f.x > max_x) max_x = f.x;
                            if (f.y > max_y) max_y = f.y;
                            const int grid_index = (f.y % T) * T + (f.x % T);
                            const std::size_t byte_off = static_cast<std::size_t>(grid_index) * lm_step +
                                                         static_cast<std::size_t>((f.y / T) * W + (f.x / T));
                            const uint32_t packed = (static_cast<uint32_t>(f.label & 7) << 29) |
                                                    static_cast<uint32_t>(byte_off);
                            cache.packed_features.push_back(packed);
                        }
                        cl.count = cache.packed_features.size() - cl.begin;
                        if (cl.count > 0)
                        {
                            cl.min_fx = min_x;
                            cl.min_fy = min_y;
                            cl.max_fx = max_x;
                            cl.max_fy = max_y;
                        }
                    }
                }
                cache.valid = true;
            }
            compiled_cache = &cache;
        }
    }
#endif

#pragma omp declare reduction \
    (omp_insert: std::vector<Match>: omp_out.insert(omp_out.end(), omp_in.begin(), omp_in.end()))

#pragma omp parallel for schedule(dynamic, 16) reduction(omp_insert:matches)
    for (size_t template_id = 0; template_id < template_pyramids.size(); ++template_id)
    {
        const TemplatePyramid &tp = template_pyramids[template_id];
        // First match over the whole image at the lowest pyramid level
        /// @todo Factor this out into separate function
        const std::vector<LinearMemories> &lowest_lm = lm_pyramid.back();

        SearchScratch transient;
        int worker = 0;
#ifdef _OPENMP
        worker = omp_get_thread_num();
#endif
        SearchScratch &scratch = options.reuse_search_buffers ? workspace.search_workers[worker] : transient;
        std::vector<Match> &candidates = scratch.candidates;
        candidates.clear();
        {
            int lowest_start = static_cast<int>(tp.size() - 1);
            int lowest_T = T_at_level.back();
            const Template &templ = tp[lowest_start];
#if defined(SBM_HAS_X86_SSE)
            if (options.fused_local_search && options.direct_8bit_search && threshold >= 0.f && templ.features.size() < 8192)
            {
                const CompiledLayer *cl = (compiled_cache != nullptr && lowest_start < pyramid_levels)
                    ? &compiled_cache->layers[template_id * static_cast<std::size_t>(pyramid_levels) + static_cast<std::size_t>(lowest_start)]
                    : nullptr;
                const uint32_t *pbase = compiled_cache != nullptr ? compiled_cache->packed_features.data() : nullptr;
                searchCoarseSSE(lowest_lm[0], templ, sizes.back(), lowest_T, threshold,
                                class_id, int(template_id), candidates, scratch.local_streams, cl, pbase);
            }
            else
#endif
            {
                // Compute similarity maps for each ColorGradient at lowest pyramid level
                Mat &similarities = scratch.coarse_similarities;
                int num_features = static_cast<int>(templ.features.size());

                if (templ.features.size() < 64){
                    similarity_64(lowest_lm[0], templ, similarities, sizes.back(), lowest_T);
                    if (!options.direct_8bit_search) similarities.convertTo(similarities, CV_16U);
                }else if (templ.features.size() < 8192){
                    similarity(lowest_lm[0], templ, similarities, sizes.back(), lowest_T);
                }else{
                    CV_Error(Error::StsBadArg, "feature size too large");
                }

                // Find initial matches
                if (similarities.type() == CV_8UC1)
                    collectCandidates<uchar>(similarities, num_features, threshold, lowest_T,
                                             class_id, int(template_id), candidates);
                else
                    collectCandidates<ushort>(similarities, num_features, threshold, lowest_T,
                                              class_id, int(template_id), candidates);
            }
        }


        // Locally refine each match by marching up the pyramid
        for (int l = pyramid_levels - 2; l >= 0 && !candidates.empty(); --l)
        {
            const std::vector<LinearMemories> &lms = lm_pyramid[l];
            int T = T_at_level[l];
            int start = static_cast<int>(l);
            Size size = sizes[l];
            int border = 8 * T;
            int offset = T / 2 + (T % 2 - 1);
            int max_x = size.width - tp[start].width - border;
            int max_y = size.height - tp[start].height - border;

            // Project, clamp, and deduplicate identical (x/T, y/T) local search patches
            // within this template; identical patches always yield identical refined matches.
            std::vector<uint64_t> &grid_keys = scratch.grid_keys;
            grid_keys.clear();
            grid_keys.reserve(candidates.size());
            for (int m = 0; m < (int)candidates.size(); ++m)
            {
                int x = candidates[m].x * 2 + 1;
                int y = candidates[m].y * 2 + 1;
                x = std::min(std::max(x, border), max_x);
                y = std::min(std::max(y, border), max_y);
                const uint32_t gx = static_cast<uint32_t>(x / T);
                const uint32_t gy = static_cast<uint32_t>(y / T);
                grid_keys.push_back((static_cast<uint64_t>(gy) << 32) | gx);
            }
            if (grid_keys.size() > 1)
            {
                std::sort(grid_keys.begin(), grid_keys.end());
                grid_keys.erase(std::unique(grid_keys.begin(), grid_keys.end()), grid_keys.end());
            }

            const unsigned min_raw_keep = (threshold > 0.f && !tp[start].features.empty())
                ? detail::minRawAtLeast(static_cast<int>(tp[start].features.size()), threshold)
                : 0u;

            candidates.clear();
            Mat &similarities2 = scratch.local_similarities;
            for (std::size_t m = 0; m < grid_keys.size(); ++m)
            {
                const int gx = static_cast<int>(static_cast<uint32_t>(grid_keys[m]));
                const int gy = static_cast<int>(static_cast<uint32_t>(grid_keys[m] >> 32));
                const int x = gx * T;
                const int y = gy * T;

                detail::LocalMaximum best;
#if defined(SBM_HAS_X86_SSE)
                if (options.fused_local_search && options.integer_local_max && size.width / T >= 16) {
                    const CompiledLayer *cl = compiled_cache != nullptr
                        ? &compiled_cache->layers[template_id * static_cast<std::size_t>(pyramid_levels) + static_cast<std::size_t>(start)]
                        : nullptr;
                    const uint32_t *pbase = compiled_cache != nullptr ? compiled_cache->packed_features.data() : nullptr;
                    best = similarityLocalMaximum(lms[0], tp[start], size, T, Point(x, y),
                                                  scratch.local_streams, min_raw_keep, cl, pbase);
                } else
#endif
                {
                    // Compute local similarity maps for each ColorGradient.
                    int numFeatures = 0;
                    {
                        const Template &templ = tp[start];
                        numFeatures += static_cast<int>(templ.features.size());
                        if (templ.features.size() < 64) {
                            similarityLocal_64(lms[0], templ, similarities2, size, T, Point(x, y));
                            if (!options.direct_8bit_search) similarities2.convertTo(similarities2, CV_16U);
                        } else if (templ.features.size() < 8192) {
                            similarityLocal(lms[0], templ, similarities2, size, T, Point(x, y));
                        } else {
                            CV_Error(Error::StsBadArg, "feature size too large");
                        }
                    }
                    best = options.integer_local_max
                        ? detail::localMaximum(similarities2, numFeatures)
                        : (similarities2.type() == CV_8UC1 ? floatLocalMaximum<uchar>(similarities2, numFeatures)
                                                          : floatLocalMaximum<ushort>(similarities2, numFeatures));
                }
                if (best.score >= threshold)
                {
                    candidates.emplace_back((gx - 8 + best.col) * T + offset,
                                            (gy - 8 + best.row) * T + offset,
                                            best.score, class_id, int(template_id));
                }
            }
        }

        matches.insert(matches.end(), candidates.begin(), candidates.end());
    }
}

int Detector::addTemplate(const Mat source, const std::string &class_id,
                          const Mat &object_mask, int num_features)
{
    std::vector<TemplatePyramid> &template_pyramids = class_templates[class_id];
    int template_id = static_cast<int>(template_pyramids.size());

    TemplatePyramid tp;
    tp.resize(pyramid_levels);

    {
        // Extract a template at each pyramid level
        Ptr<ColorGradientPyramid> qp = modality->process(source, object_mask);

        if(num_features > 0)
        qp->num_features = num_features;

        for (int l = 0; l < pyramid_levels; ++l)
        {
            /// @todo Could do mask subsampling here instead of in pyrDown()
            if (l > 0)
                qp->pyrDown();

            bool success = qp->extractTemplate(tp[l]);
            if (!success)
                return -1;
        }
    }

    //    Rect bb =
    cropTemplates(tp);

    /// @todo Can probably avoid a copy of tp here with swap
    template_pyramids.push_back(tp);
    return template_id;
}

static cv::Point2f rotate2d(const cv::Point2f inPoint, const double angRad)
{
    cv::Point2f outPoint;
    //CW rotation
    outPoint.x = std::cos(angRad)*inPoint.x - std::sin(angRad)*inPoint.y;
    outPoint.y = std::sin(angRad)*inPoint.x + std::cos(angRad)*inPoint.y;
    return outPoint;
}

static cv::Point2f rotatePoint(const cv::Point2f inPoint, const cv::Point2f center, const double angRad)
{
    return rotate2d(inPoint - center, angRad) + center;
}

int Detector::addTemplate_rotate(const string &class_id, int zero_id,
                                 float theta, cv::Point2f center)
{
    std::vector<TemplatePyramid> &template_pyramids = class_templates[class_id];
    int template_id = static_cast<int>(template_pyramids.size());

    const auto& to_rotate_tp = template_pyramids[zero_id];

    TemplatePyramid tp;
    tp.resize(pyramid_levels);

    for (int l = 0; l < pyramid_levels; ++l)
    {
        if(l>0) center /= 2;

        for(auto& f: to_rotate_tp[l].features){
            Point2f p;
            p.x = f.x + to_rotate_tp[l].tl_x;
            p.y = f.y + to_rotate_tp[l].tl_y;
            Point2f p_rot = rotatePoint(p, center, -theta/180*CV_PI);

            Feature f_new;
            f_new.x = int(p_rot.x + 0.5f);
            f_new.y = int(p_rot.y + 0.5f);

            f_new.theta = f.theta - theta;
            while(f_new.theta > 360) f_new.theta -= 360;
            while(f_new.theta < 0) f_new.theta += 360;

            f_new.label = int(f_new.theta * 16 / 360 + 0.5f);
            f_new.label &= 7;


            tp[l].features.push_back(f_new);
        }
        tp[l].pyramid_level = l;
    }

    cropTemplates(tp);

    template_pyramids.push_back(tp);
    return template_id;
}
const std::vector<Template> &Detector::getTemplates(const std::string &class_id, int template_id) const
{
    TemplatesMap::const_iterator i = class_templates.find(class_id);
    CV_Assert(i != class_templates.end());
    CV_Assert(i->second.size() > size_t(template_id));
    return i->second[template_id];
}

int Detector::numTemplates() const
{
    int ret = 0;
    TemplatesMap::const_iterator i = class_templates.begin(), iend = class_templates.end();
    for (; i != iend; ++i)
        ret += static_cast<int>(i->second.size());
    return ret;
}

int Detector::numTemplates(const std::string &class_id) const
{
    TemplatesMap::const_iterator i = class_templates.find(class_id);
    if (i == class_templates.end())
        return 0;
    return static_cast<int>(i->second.size());
}

std::vector<std::string> Detector::classIds() const
{
    std::vector<std::string> ids;
    TemplatesMap::const_iterator i = class_templates.begin(), iend = class_templates.end();
    for (; i != iend; ++i)
    {
        ids.push_back(i->first);
    }

    return ids;
}

void Detector::read(const FileNode &fn)
{
    class_templates.clear();
    pyramid_levels = fn["pyramid_levels"];
    fn["T"] >> T_at_level;

    modality = makePtr<ColorGradient>();
}

void Detector::write(FileStorage &fs) const
{
    fs << "pyramid_levels" << pyramid_levels;
    fs << "T" << T_at_level;

    modality->write(fs);
}

std::string Detector::readClass(const FileNode &fn, const std::string &class_id_override)
{
    // Detector should not already have this class
    String class_id;
    if (class_id_override.empty())
    {
        String class_id_tmp = fn["class_id"];
        CV_Assert(class_templates.find(class_id_tmp) == class_templates.end());
        class_id = class_id_tmp;
    }
    else
    {
        class_id = class_id_override;
    }

    TemplatesMap::value_type v(class_id, std::vector<TemplatePyramid>());
    std::vector<TemplatePyramid> &tps = v.second;
    int expected_id = 0;

    FileNode tps_fn = fn["template_pyramids"];
    tps.resize(tps_fn.size());
    FileNodeIterator tps_it = tps_fn.begin(), tps_it_end = tps_fn.end();
    for (; tps_it != tps_it_end; ++tps_it, ++expected_id)
    {
        int template_id = (*tps_it)["template_id"];
        CV_Assert(template_id == expected_id);
        FileNode templates_fn = (*tps_it)["templates"];
        tps[template_id].resize(templates_fn.size());

        FileNodeIterator templ_it = templates_fn.begin(), templ_it_end = templates_fn.end();
        int idx = 0;
        for (; templ_it != templ_it_end; ++templ_it)
        {
            tps[template_id][idx++].read(*templ_it);
        }
    }

    class_templates.insert(v);
    return class_id;
}

void Detector::writeClass(const std::string &class_id, FileStorage &fs) const
{
    TemplatesMap::const_iterator it = class_templates.find(class_id);
    CV_Assert(it != class_templates.end());
    const std::vector<TemplatePyramid> &tps = it->second;

    fs << "class_id" << it->first;
    fs << "pyramid_levels" << pyramid_levels;
    fs << "template_pyramids"
       << "[";
    for (size_t i = 0; i < tps.size(); ++i)
    {
        const TemplatePyramid &tp = tps[i];
        fs << "{";
        fs << "template_id" << int(i); //TODO is this cast correct? won't be good if rolls over...
        fs << "templates"
           << "[";
        for (size_t j = 0; j < tp.size(); ++j)
        {
            fs << "{";
            tp[j].write(fs);
            fs << "}"; // current template
        }
        fs << "]"; // templates
        fs << "}"; // current pyramid
    }
    fs << "]"; // pyramids
}

void Detector::readClasses(const std::vector<std::string> &class_ids,
                           const std::string &format)
{
    for (size_t i = 0; i < class_ids.size(); ++i)
    {
        const String &class_id = class_ids[i];
        String filename = cv::format(format.c_str(), class_id.c_str());
        FileStorage fs(filename, FileStorage::READ);
        readClass(fs.root());
    }
}

void Detector::writeClasses(const std::string &format) const
{
    TemplatesMap::const_iterator it = class_templates.begin(), it_end = class_templates.end();
    for (; it != it_end; ++it)
    {
        const String &class_id = it->first;
        String filename = cv::format(format.c_str(), class_id.c_str());
        FileStorage fs(filename, FileStorage::WRITE);
        writeClass(class_id, fs);
    }
}

} // namespace line2Dup
