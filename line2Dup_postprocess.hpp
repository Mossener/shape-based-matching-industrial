#ifndef LINE2DUP_POSTPROCESS_HPP
#define LINE2DUP_POSTPROCESS_HPP

#include "line2Dup.h"
#include <opencv2/imgproc.hpp>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace line2Dup {

struct NmsOptions {
    float iou_threshold = 0.3f;
    bool class_agnostic = false;
    int max_detections = 0; // 0 = unlimited
};

struct RefinedMatch {
    Match base;
    float x = 0.f;           // refined cropped feature origin x (in query coordinates)
    float y = 0.f;           // refined cropped feature origin y (in query coordinates)
    float delta_angle = 0.f; // refined rotation offset in degrees (CCW positive, matching image coords)
    float refined_score = 0.f; // continuous unsigned gradient cosine alignment in [0, 100]
    bool improved = false;
};

struct RefineOptions {
    float initial_xy_step = 2.0f;    // pixels; should be >= T_level0 / 2
    float initial_angle_step = 1.0f; // degrees; should be >= angle_step / 2
    int levels = 5;                  // step halving iterations
    float weak_threshold = 20.0f;    // gradient magnitude floor for normalized edge field
    bool use_signed_polarity = false; // false = unsigned 180-deg alignment (matches LINEMOD)
};

// Precomputed gradient field for fast multi-candidate subpixel refinement.
// Stores Sobel (dx, dy) masked by weak_threshold: the magnitude profile forms a
// sharp unimodal ridge centered on the true subpixel edge, while unit-normalized
// cosine alignment at the converged pose provides a 0..100 verification score.
struct GradientField {
    cv::Mat gx; // CV_32FC1, Sobel dx (0 where magnitude <= weak_threshold)
    cv::Mat gy; // CV_32FC1, Sobel dy (0 where magnitude <= weak_threshold)

    void build(const cv::Mat& scene, float weak_threshold = 20.0f) {
        CV_Assert(!scene.empty() && scene.depth() == CV_8U && (scene.channels() == 1 || scene.channels() == 3));
        cv::Mat gray;
        if (scene.channels() == 3) cv::cvtColor(scene, gray, cv::COLOR_BGR2GRAY);
        else gray = scene;

        cv::Mat smooth, dx, dy;
        cv::GaussianBlur(gray, smooth, cv::Size(7, 7), 0, 0, cv::BORDER_REPLICATE);
        cv::Sobel(smooth, dx, CV_32F, 1, 0, 3, 1.0, 0.0, cv::BORDER_REPLICATE);
        cv::Sobel(smooth, dy, CV_32F, 0, 1, 3, 1.0, 0.0, cv::BORDER_REPLICATE);

        gx.create(gray.size(), CV_32F);
        gy.create(gray.size(), CV_32F);
        const float thresh_sq = weak_threshold * weak_threshold;
        for (int r = 0; r < gray.rows; ++r) {
            const float* dx_r = dx.ptr<float>(r);
            const float* dy_r = dy.ptr<float>(r);
            float* gx_r = gx.ptr<float>(r);
            float* gy_r = gy.ptr<float>(r);
            for (int c = 0; c < gray.cols; ++c) {
                const float vx = dx_r[c], vy = dy_r[c];
                if (vx * vx + vy * vy > thresh_sq) {
                    gx_r[c] = vx;
                    gy_r[c] = vy;
                } else {
                    gx_r[c] = 0.0f;
                    gy_r[c] = 0.0f;
                }
            }
        }
    }
};

namespace detail {

inline float rectIoU(const cv::Rect2f& a, const cv::Rect2f& b) {
    const float x1 = std::max(a.x, b.x);
    const float y1 = std::max(a.y, b.y);
    const float x2 = std::min(a.x + a.width, b.x + b.width);
    const float y2 = std::min(a.y + a.height, b.y + b.height);
    const float inter = std::max(0.0f, x2 - x1) * std::max(0.0f, y2 - y1);
    const float area = a.area() + b.area() - inter;
    return area > 0.0f ? (inter / area) : 0.0f;
}

inline bool sampleBilinear(const cv::Mat& gx, const cv::Mat& gy, float x, float y, float& ox, float& oy) {
    if (x < 0.0f || y < 0.0f || x >= gx.cols - 1 || y >= gx.rows - 1) return false;
    const int x0 = static_cast<int>(x);
    const int y0 = static_cast<int>(y);
    const float fx = x - static_cast<float>(x0);
    const float fy = y - static_cast<float>(y0);
    const float w00 = (1.0f - fx) * (1.0f - fy);
    const float w10 = fx * (1.0f - fy);
    const float w01 = (1.0f - fx) * fy;
    const float w11 = fx * fy;

    const float* gx0 = gx.ptr<float>(y0);
    const float* gx1 = gx.ptr<float>(y0 + 1);
    const float* gy0 = gy.ptr<float>(y0);
    const float* gy1 = gy.ptr<float>(y0 + 1);

    ox = w00 * gx0[x0] + w10 * gx0[x0 + 1] + w01 * gx1[x0] + w11 * gx1[x0 + 1];
    oy = w00 * gy0[x0] + w10 * gy0[x0 + 1] + w01 * gy1[x0] + w11 * gy1[x0 + 1];
    return true;
}

inline float evaluateAlignmentEnergy(const GradientField& field,
                                     const Template& templ,
                                     const std::vector<float>& feat_cos,
                                     const std::vector<float>& feat_sin,
                                     float cx, float cy,
                                     float tx, float ty, float delta_deg,
                                     bool use_signed_polarity) {
    const std::size_t n = templ.features.size();
    if (n == 0) return 0.0f;
    const float rad = delta_deg * static_cast<float>(CV_PI / 180.0);
    const float ca = std::cos(rad);
    const float sa = std::sin(rad);
    float sum = 0.0f;
    for (std::size_t i = 0; i < n; ++i) {
        const float dx = static_cast<float>(templ.features[i].x) - cx;
        const float dy = static_cast<float>(templ.features[i].y) - cy;
        const float px = tx + cx + ca * dx - sa * dy;
        const float py = ty + cy + sa * dx + ca * dy;
        float gx = 0.0f, gy = 0.0f;
        if (!sampleBilinear(field.gx, field.gy, px, py, gx, gy)) continue;
        const float nx = ca * feat_cos[i] - sa * feat_sin[i];
        const float ny = sa * feat_cos[i] + ca * feat_sin[i];
        const float mag = std::sqrt(gx * gx + gy * gy);
        if (mag <= 1e-6f) continue;
        // Blend magnitude (sharp subpixel ridge) with cosine^2 (sharp angular selectivity)
        const float cos_val = (gx * nx + gy * ny) / mag;
        const float aligned = use_signed_polarity ? std::max(0.0f, cos_val) : std::fabs(cos_val);
        sum += mag * aligned * aligned;
    }
    return sum / static_cast<float>(n);
}

inline float evaluateCosineScore(const GradientField& field,
                                 const Template& templ,
                                 const std::vector<float>& feat_cos,
                                 const std::vector<float>& feat_sin,
                                 float cx, float cy,
                                 float tx, float ty, float delta_deg,
                                 bool use_signed_polarity) {
    const std::size_t n = templ.features.size();
    if (n == 0) return 0.0f;
    const float rad = delta_deg * static_cast<float>(CV_PI / 180.0);
    const float ca = std::cos(rad);
    const float sa = std::sin(rad);
    float sum = 0.0f;
    for (std::size_t i = 0; i < n; ++i) {
        const float dx = static_cast<float>(templ.features[i].x) - cx;
        const float dy = static_cast<float>(templ.features[i].y) - cy;
        const float px = tx + cx + ca * dx - sa * dy;
        const float py = ty + cy + sa * dx + ca * dy;
        float gx = 0.0f, gy = 0.0f;
        if (!sampleBilinear(field.gx, field.gy, px, py, gx, gy)) continue;
        const float mag = std::sqrt(gx * gx + gy * gy);
        if (mag <= 1e-6f) continue;
        const float nx = ca * feat_cos[i] - sa * feat_sin[i];
        const float ny = sa * feat_cos[i] + ca * feat_sin[i];
        const float dot = (gx * nx + gy * ny) / mag;
        sum += use_signed_polarity ? std::max(0.0f, dot) : std::fabs(dot);
    }
    return (sum * 100.0f) / static_cast<float>(n);
}

} // namespace detail

// Greedy spatial Non-Maximum Suppression using each template's level-0 feature extent.
inline std::vector<Match> spatialNMS(const Detector& detector,
                                     const std::vector<Match>& matches,
                                     const NmsOptions& options = NmsOptions()) {
    if (matches.empty()) return {};
    std::vector<Match> sorted = matches;
    std::sort(sorted.begin(), sorted.end(), [](const Match& a, const Match& b) {
        if (a.similarity != b.similarity) return a.similarity > b.similarity;
        if (a.template_id != b.template_id) return a.template_id < b.template_id;
        if (a.class_id != b.class_id) return a.class_id < b.class_id;
        if (a.y != b.y) return a.y < b.y;
        return a.x < b.x;
    });

    std::vector<Match> kept;
    std::vector<cv::Rect2f> kept_boxes;
    kept.reserve(sorted.size());
    kept_boxes.reserve(sorted.size());

    for (const auto& m : sorted) {
        const auto& layer0 = detector.getTemplates(m.class_id, m.template_id).front();
        const cv::Rect2f box(static_cast<float>(m.x), static_cast<float>(m.y),
                             static_cast<float>(layer0.width + 1),
                             static_cast<float>(layer0.height + 1));
        bool suppressed = false;
        for (std::size_t i = 0; i < kept.size(); ++i) {
            if (!options.class_agnostic && kept[i].class_id != m.class_id) continue;
            if (detail::rectIoU(box, kept_boxes[i]) > options.iou_threshold) {
                suppressed = true;
                break;
            }
        }
        if (!suppressed) {
            kept.push_back(m);
            kept_boxes.push_back(box);
            if (options.max_detections > 0 && static_cast<int>(kept.size()) >= options.max_detections)
                break;
        }
    }
    return kept;
}

// Continuous subpixel (x, y) and small-angle refinement around a discrete Match
// using multi-scale pattern search on the bilinearly interpolated unit gradient field.
inline RefinedMatch refineMatchSubpixel(const GradientField& field,
                                        const Template& level0_template,
                                        const Match& match,
                                        const RefineOptions& options = RefineOptions()) {
    RefinedMatch out;
    out.base = match;
    out.x = static_cast<float>(match.x);
    out.y = static_cast<float>(match.y);
    out.delta_angle = 0.0f;

    const std::size_t n = level0_template.features.size();
    if (n == 0 || field.gx.empty() || field.gy.empty()) return out;

    bool has_theta = false;
    float cx = 0.0f, cy = 0.0f;
    for (const auto& f : level0_template.features) {
        cx += static_cast<float>(f.x);
        cy += static_cast<float>(f.y);
        if (f.theta != 0.0f) has_theta = true;
    }
    cx /= static_cast<float>(n);
    cy /= static_cast<float>(n);

    std::vector<float> feat_cos(n), feat_sin(n);
    for (std::size_t i = 0; i < n; ++i) {
        const float deg = has_theta
            ? level0_template.features[i].theta
            : static_cast<float>(level0_template.features[i].label) * 22.5f;
        const float rad = deg * static_cast<float>(CV_PI / 180.0);
        feat_cos[i] = std::cos(rad);
        feat_sin[i] = std::sin(rad);
    }

    const float initial_energy = detail::evaluateAlignmentEnergy(
        field, level0_template, feat_cos, feat_sin, cx, cy,
        out.x, out.y, out.delta_angle, options.use_signed_polarity);
    float best_energy = initial_energy;
    float best_x = out.x;
    float best_y = out.y;
    float best_a = out.delta_angle;

    // Coarse-to-fine joint search: capture up to +-2*initial_xy_step on iteration 0,
    // then refine (x, y, delta_angle) jointly with step halving.
    float step_xy = options.initial_xy_step;
    float step_a = options.initial_angle_step;
    for (int iter = 0; iter < options.levels; ++iter) {
        bool moved = true;
        int sub = 0;
        const int a_min = step_a > 0.0f ? -1 : 0;
        const int a_max = step_a > 0.0f ?  1 : 0;
        const int xy_rad = (iter == 0) ? 2 : 1;
        while (moved && sub < 4) {
            moved = false;
            ++sub;
            const float cur_x = best_x, cur_y = best_y, cur_a = best_a;
            for (int da = a_min; da <= a_max; ++da) {
                const float cand_a = cur_a + da * step_a;
                for (int dy = -xy_rad; dy <= xy_rad; ++dy) {
                    const float cand_y = cur_y + dy * step_xy;
                    for (int dx = -xy_rad; dx <= xy_rad; ++dx) {
                        if (dx == 0 && dy == 0 && da == 0) continue;
                        const float cand_x = cur_x + dx * step_xy;
                        const float s = detail::evaluateAlignmentEnergy(
                            field, level0_template, feat_cos, feat_sin, cx, cy,
                            cand_x, cand_y, cand_a, options.use_signed_polarity);
                        if (s > best_energy) {
                            best_energy = s;
                            best_x = cand_x;
                            best_y = cand_y;
                            best_a = cand_a;
                            moved = true;
                        }
                    }
                }
            }
        }
        step_xy *= 0.5f;
        step_a *= 0.5f;
    }

    out.x = best_x;
    out.y = best_y;
    out.delta_angle = best_a;
    out.refined_score = detail::evaluateCosineScore(
        field, level0_template, feat_cos, feat_sin, cx, cy,
        best_x, best_y, best_a, options.use_signed_polarity);
    out.improved = best_energy > initial_energy;
    return out;
}

inline std::vector<RefinedMatch> refineMatchesSubpixel(const Detector& detector,
                                                       const cv::Mat& scene,
                                                       const std::vector<Match>& matches,
                                                       const RefineOptions& options = RefineOptions()) {
    if (matches.empty()) return {};
    GradientField field;
    field.build(scene, options.weak_threshold);
    std::vector<RefinedMatch> results;
    results.reserve(matches.size());
    for (const auto& m : matches) {
        const auto& layer0 = detector.getTemplates(m.class_id, m.template_id).front();
        results.push_back(refineMatchSubpixel(field, layer0, m, options));
    }
    return results;
}

} // namespace line2Dup

#endif // LINE2DUP_POSTPROCESS_HPP
