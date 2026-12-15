// Evaluation harness for spatial NMS, continuous subpixel/angle refinement,
// and negative-image false-positive testing.
#include "line2Dup.h"
#include "line2Dup_postprocess.hpp"
#include <opencv2/imgproc.hpp>
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

int align16(int v) { return (v + 15) / 16 * 16; }

cv::Mat padded(const cv::Mat& image, int border) {
    cv::Mat result;
    cv::copyMakeBorder(image, result, border,
        align16(image.rows + 2 * border) - image.rows - border,
        border, align16(image.cols + 2 * border) - image.cols - border,
        cv::BORDER_CONSTANT, cv::Scalar::all(0));
    return result;
}

// Render the synthetic part directly at a continuous subpixel center (cx, cy) and angle (deg, CW in image coords).
void drawPartAt(cv::Mat& canvas, cv::Point2f center, float angle_deg) {
    const float rad = angle_deg * static_cast<float>(CV_PI / 180.0);
    const float ca = std::cos(rad), sa = std::sin(rad);
    auto xf = [&](float x, float y) -> cv::Point {
        const float dx = x - 80.f, dy = y - 80.f;
        return cv::Point(
            cvRound((center.x + ca * dx - sa * dy) * 16.f),
            cvRound((center.y + sa * dx + ca * dy) * 16.f));
    };
    std::vector<cv::Point> poly{
        xf(28, 28), xf(112, 28), xf(132, 56),
        xf(104, 76), xf(132, 132), xf(28, 132)
    };
    cv::fillPoly(canvas, std::vector<std::vector<cv::Point>>{poly}, cv::Scalar(210), cv::LINE_AA, 4);
    cv::circle(canvas, xf(60, 62), 14 * 16, cv::Scalar(0), -1, cv::LINE_AA, 4);
    std::vector<cv::Point> slot{xf(52, 98), xf(88, 98), xf(88, 110), xf(52, 110)};
    cv::fillPoly(canvas, std::vector<std::vector<cv::Point>>{slot}, cv::Scalar(30), cv::LINE_AA, 4);
}

cv::Mat renderTemplate() {
    cv::Mat img(160, 160, CV_8UC1, cv::Scalar(0));
    drawPartAt(img, {80.f, 80.f}, 0.f);
    return img;
}

} // namespace

int main() {
    try {
        cv::setNumThreads(1);
        const cv::Mat templ = renderTemplate();
        const int train_pad = 32;
        const cv::Mat train = padded(templ, train_pad);
        cv::Mat mask = cv::Mat::zeros(train.size(), CV_8UC1);
        mask(cv::Rect(train_pad, train_pad, templ.cols, templ.rows)).setTo(255);

        line2Dup::Detector detector(64, {4, 8}, 20.f, 40.f);
        const int id0 = detector.addTemplate(train, "part", mask);
        if (id0 < 0) throw std::runtime_error("Failed to train base template");

        // Build small rotation bank around 0 deg in 4-deg steps to test subpixel + continuous angle recovery.
        const cv::Point2f rot_center(train.cols * 0.5f, train.rows * 0.5f);
        std::vector<float> bank_angles{0.f};
        for (int a = -12; a <= 12; a += 4) {
            if (a == 0) continue;
            detector.addTemplate_rotate("part", id0, static_cast<float>(a), rot_center);
            bank_angles.push_back(static_cast<float>(a));
        }

        const int border = align16(160 + 32);
        line2Dup::MatchWorkspace workspace;
        const line2Dup::MatchOptions mopt;

        // =====================================================================
        // 1. Continuous Subpixel & Angle Refinement Accuracy Test
        // =====================================================================
        std::cout << std::fixed << std::setprecision(3);
        std::cout << "=== 1. Continuous Subpixel & Angle Refinement ===" << std::endl;
        struct PoseCase { float cx, cy, angle_deg; };
        const std::vector<PoseCase> cases{
            {256.35f, 272.70f,  1.35f},
            {290.80f, 244.25f, -1.25f},
            {220.40f, 300.60f,  5.60f},
        };
        const auto& base_layer0 = detector.getTemplates("part", id0).front();
        // Template centroid relative to cropped feature origin (tl_x, tl_y):
        // Original part center in train image is (train_pad + 80, train_pad + 80).
        for (const auto& tc : cases) {
            cv::Mat scene = cv::Mat::zeros(512, 512, CV_8UC1);
            drawPartAt(scene, {tc.cx, tc.cy}, tc.angle_deg);
            cv::Mat query = padded(scene, border);

            auto raw = detector.match(query, 75.f, workspace, mopt, nullptr, {"part"});
            auto nms = line2Dup::spatialNMS(detector, raw, {0.3f, false, 5});
            if (nms.empty()) throw std::runtime_error("Missed synthetic positive target");

            line2Dup::RefineOptions ropt;
            ropt.initial_xy_step = 2.0f;
            ropt.initial_angle_step = 1.5f;
            ropt.levels = 6;
            auto refined = line2Dup::refineMatchesSubpixel(detector, query, {nms.front()}, ropt);
            const auto& r = refined.front();
            const auto& layer0 = detector.getTemplates(r.base.class_id, r.base.template_id).front();

            // Compute predicted part center from discrete vs refined feature origin.
            // Note: addTemplate_rotate rotates by -theta_deg (CCW), while drawPartAt uses +angle_deg (CW).
            const float bank_cw = -bank_angles[static_cast<std::size_t>(r.base.template_id)];
            const float pred_angle_disc = bank_cw;
            const float pred_angle_ref  = bank_cw + r.delta_angle;

            // Feature centroid in layer0
            float fcx = 0.f, fcy = 0.f;
            for (const auto& f : layer0.features) { fcx += f.x; fcy += f.y; }
            fcx /= static_cast<float>(layer0.features.size());
            fcy /= static_cast<float>(layer0.features.size());

            // Rotate template's reference part center around rot_center when tid != 0
            const float bank_rad = -bank_angles[static_cast<std::size_t>(r.base.template_id)] * static_cast<float>(CV_PI / 180.0);
            const float part_rel_x = (train_pad + 80.f) - rot_center.x;
            const float part_rel_y = (train_pad + 80.f) - rot_center.y;
            const float rot_part_x = rot_center.x + std::cos(bank_rad) * part_rel_x - std::sin(bank_rad) * part_rel_y;
            const float rot_part_y = rot_center.y + std::sin(bank_rad) * part_rel_x + std::cos(bank_rad) * part_rel_y;
            const float part_in_layer_x = rot_part_x - static_cast<float>(layer0.tl_x);
            const float part_in_layer_y = rot_part_y - static_cast<float>(layer0.tl_y);
            const float dx_c = part_in_layer_x - fcx;
            const float dy_c = part_in_layer_y - fcy;
            const float drad = r.delta_angle * static_cast<float>(CV_PI / 180.0);
            const float disc_cx = static_cast<float>(r.base.x - border) + part_in_layer_x;
            const float disc_cy = static_cast<float>(r.base.y - border) + part_in_layer_y;
            const float ref_cx  = (r.x - border) + fcx + std::cos(drad) * dx_c - std::sin(drad) * dy_c;
            const float ref_cy  = (r.y - border) + fcy + std::sin(drad) * dx_c + std::cos(drad) * dy_c;

            const float err_disc_xy = std::hypot(disc_cx - tc.cx, disc_cy - tc.cy);
            const float err_ref_xy  = std::hypot(ref_cx - tc.cx, ref_cy - tc.cy);
            const float err_disc_a  = std::fabs(pred_angle_disc - tc.angle_deg);
            const float err_ref_a   = std::fabs(pred_angle_ref - tc.angle_deg);

            std::cout << "  GT=(" << tc.cx << "," << tc.cy << "," << tc.angle_deg << "deg) [tid=" << r.base.template_id
                      << ", bank=" << bank_cw << ", dA=" << r.delta_angle << "] | "
                      << "Discrete err=(" << err_disc_xy << "px, " << err_disc_a << "deg) -> "
                      << "Refined err=(" << err_ref_xy << "px, " << err_ref_a << "deg) "
                      << "score=" << r.refined_score << std::endl;

            // Note: addTemplate_rotate rotates by -theta_deg in image coords,
            // so template_id with bank_angles[tid] corresponds to CW angle -bank_angles[tid].
            // Wait: if angle_deg < 0, bank_angles[tid] > 0 (since -bank_angles[tid] < 0).
            if (err_ref_xy > 0.5f || err_ref_a > 0.5f)
                throw std::runtime_error("Subpixel/angle refinement error exceeded 0.5px / 0.5deg");
        }
        (void)base_layer0;

        // =====================================================================
        // 2. Multi-Object Spatial NMS Test
        // =====================================================================
        std::cout << "=== 2. Multi-Object Spatial NMS ===" << std::endl;
        {
            cv::Mat scene = cv::Mat::zeros(640, 640, CV_8UC1);
            const std::vector<cv::Point2f> gt_centers{{140.f, 150.f}, {460.f, 170.f}, {300.f, 450.f}};
            for (const auto& c : gt_centers) drawPartAt(scene, c, 0.f);
            cv::Mat query = padded(scene, border);
            auto raw = detector.match(query, 80.f, workspace, mopt, nullptr, {"part"});
            auto nms = line2Dup::spatialNMS(detector, raw, {0.3f, false, 0});
            std::cout << "  Raw candidates=" << raw.size() << " -> After spatialNMS=" << nms.size()
                      << " (expected 3)" << std::endl;
            if (nms.size() != 3)
                throw std::runtime_error("Expected exactly 3 detections after spatialNMS");
        }

        // =====================================================================
        // 3. Negative-Image / Clutter False-Positive Evaluation
        // =====================================================================
        std::cout << "=== 3. Negative-Image False-Positive Evaluation (threshold=85) ===" << std::endl;
        struct NegScene { std::string name; cv::Mat img; };
        std::vector<NegScene> negatives;
        {
            negatives.push_back({"blank_black", cv::Mat::zeros(512, 512, CV_8UC1)});

            cv::Mat noise(512, 512, CV_8UC1);
            cv::RNG rng(42);
            rng.fill(noise, cv::RNG::NORMAL, 128, 35);
            negatives.push_back({"gaussian_noise", noise});

            cv::Mat lines = cv::Mat::zeros(512, 512, CV_8UC1);
            for (int i = 0; i < 60; ++i) {
                cv::Point p1(rng.uniform(0, 512), rng.uniform(0, 512));
                cv::Point p2(rng.uniform(0, 512), rng.uniform(0, 512));
                cv::line(lines, p1, p2, cv::Scalar(200), 2, cv::LINE_AA);
            }
            negatives.push_back({"random_lines", lines});

            cv::Mat grid = cv::Mat::zeros(512, 512, CV_8UC1);
            for (int y = 0; y < 512; y += 32) cv::line(grid, {0, y}, {511, y}, cv::Scalar(180), 2);
            for (int x = 0; x < 512; x += 32) cv::line(grid, {x, 0}, {x, 511}, cv::Scalar(180), 2);
            negatives.push_back({"checker_grid", grid});

            cv::Mat distractors = cv::Mat::zeros(512, 512, CV_8UC1);
            cv::circle(distractors, {150, 150}, 60, cv::Scalar(210), -1, cv::LINE_AA);
            cv::circle(distractors, {350, 350}, 50, cv::Scalar(210), 4, cv::LINE_AA);
            cv::rectangle(distractors, {300, 80, 120, 40}, cv::Scalar(210), -1);
            negatives.push_back({"wrong_shapes", distractors});
        }

        int total_fp = 0;
        for (const auto& neg : negatives) {
            cv::Mat query = padded(neg.img, border);
            auto raw = detector.match(query, 85.f, workspace, mopt, nullptr, {"part"});
            auto nms = line2Dup::spatialNMS(detector, raw, {0.3f, false, 0});
            const float top = nms.empty() ? 0.f : nms.front().similarity;
            total_fp += static_cast<int>(nms.size());
            std::cout << "  " << std::left << std::setw(16) << neg.name
                      << " | raw=" << std::setw(4) << raw.size()
                      << " | nms_fp=" << std::setw(3) << nms.size()
                      << " | max_score=" << top << std::endl;
        }
        std::cout << "  Total negative-scene NMS false positives: " << total_fp << std::endl;
        if (total_fp != 0)
            throw std::runtime_error("Unexpected false positives on negative scenes at threshold 85");

        std::cout << "PASS all post-processing & negative-scene evaluations!" << std::endl;
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << std::endl;
        return 1;
    }
}
