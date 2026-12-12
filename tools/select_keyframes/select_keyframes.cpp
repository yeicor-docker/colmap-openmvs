/*
 * select_keyframes.cpp
 *
 * Quality-aware video keyframe selection for the COLMAP + OpenMVS pipeline.
 *
 * OpenMVS used to ship ExtractKeyframes, which selected video frames while
 * guaranteeing enough feature overlap between consecutive keyframes.  The
 * tool was part of the Structure-from-Motion module removed from the public
 * OpenMVS repository in commit 708bae8 (2026-12-11).  This program implements
 * the same idea directly on top of OpenCV:
 *
 *   - detect keypoints on the current keyframe (SIFT by default),
 *   - track them into every following frame with pyramidal Lucas-Kanade,
 *   - keep the keyframe while the tracked-feature overlap and the homography
 *     overlap stay above the threshold,
 *   - when either drops, pick the sharpest frame from a small recent buffer
 *     instead of blindly taking the trigger frame; frames that are still
 *     nearly aligned with the previous keyframe are not eligible, so every
 *     pair of consecutive keyframes adds some perspective change.
 *
 * Compared to fixed-fps sampling this rejects blurry and redundant frames,
 * adapts the frame rate to the camera motion, and guarantees enough shared
 * view for COLMAP to match consecutive keyframes.
 *
 * The selection strategy follows OpenMVS's SFM::KeyframeExtractor (Boost
 * Software License); this is an independent implementation using only OpenCV.
 */

#include <opencv2/calib3d.hpp>
#include <opencv2/features2d.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/video/tracking.hpp>
#include <opencv2/videoio.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

struct Options {
    std::string input;
    std::string outputDir;
    std::string prefix = "keyframe";
    std::string timestampsCsv;
    std::string detector = "SIFT";
    double overlap = 0.85;
    int maxFeatures = 3000;
    int minFeatures = 60;
    int maxDimension = 1920;
    int frameCache = 6;
    int jpegQuality = 95;
    int blurSize = 0;
    bool quiet = false;
};

struct CachedFrame {
    uint64_t index = 0;
    double timestamp = 0.0;
    cv::Mat color;
    cv::Mat gray;
    double ratio = 1.0;
    double area = 1.0;
    double sharpness = 0.0;
    size_t features = 0;
};

void printUsage(const char* program) {
    std::cout
        << "Usage: " << program << " --input VIDEO --output-dir DIR [options]\n"
        << "\n"
        << "Select quality-aware keyframes from a video for multi-view reconstruction.\n"
        << "Every decoded frame is evaluated; there is no fixed-fps sampling.\n"
        << "\n"
        << "Required:\n"
        << "  --input PATH             Input video file\n"
        << "  --output-dir DIR         Directory for the selected JPEG frames\n"
        << "\n"
        << "Selection:\n"
        << "  --prefix NAME            Output filename prefix (default: keyframe)\n"
        << "  --overlap FLOAT          Overlap threshold between keyframes, 0-1 (default: 0.85)\n"
        << "  --detector NAME          SIFT, AKAZE or ORB (default: SIFT)\n"
        << "  --max-features N         Keypoints kept per keyframe (default: 3000)\n"
        << "  --min-features N         Minimum keypoints for a usable keyframe (default: 60)\n"
        << "  --frame-cache N          Recent frames considered when choosing (default: 6)\n"
        << "  --blur-size N            Gaussian blur for optical flow, odd number (default: 0)\n"
        << "\n"
        << "Output:\n"
        << "  --max-dimension N        Downscale longest side to N, 0 = native (default: 1920)\n"
        << "  --jpeg-quality N         JPEG quality, 1-100 (default: 95)\n"
        << "  --timestamps-csv PATH    Write frame index, time and metrics as CSV\n"
        << "  --quiet                  Only print the final summary\n"
        << "  -h, --help               Show this help\n";
}

bool parseValue(int argc, char** argv, int& i, const std::string& option,
                std::string& value, std::string& error) {
    if (i + 1 >= argc) {
        error = "missing value for " + option;
        return false;
    }
    value = argv[++i];
    return true;
}

bool parseInt(const std::string& text, int& value, const std::string& option,
              std::string& error) {
    try {
        size_t used = 0;
        const long parsed = std::stol(text, &used);
        if (used != text.size()) {
            error = "invalid integer for " + option + ": '" + text + "'";
            return false;
        }
        if (parsed < std::numeric_limits<int>::min() ||
            parsed > std::numeric_limits<int>::max()) {
            error = "integer out of range for " + option + ": '" + text + "'";
            return false;
        }
        value = static_cast<int>(parsed);
        return true;
    } catch (const std::exception&) {
        error = "invalid integer for " + option + ": '" + text + "'";
        return false;
    }
}

bool parseDouble(const std::string& text, double& value, const std::string& option,
                 std::string& error) {
    try {
        size_t used = 0;
        const double parsed = std::stod(text, &used);
        if (used != text.size() || !std::isfinite(parsed)) {
            error = "invalid number for " + option + ": '" + text + "'";
            return false;
        }
        value = parsed;
        return true;
    } catch (const std::exception&) {
        error = "invalid number for " + option + ": '" + text + "'";
        return false;
    }
}

bool parseOptions(int argc, char** argv, Options& opt, std::string& error) {
    for (int i = 1; i < argc; ++i) {
        const std::string option = argv[i];
        std::string value;

        if (option == "-h" || option == "--help") {
            printUsage(argv[0]);
            std::exit(0);
        } else if (option == "--input") {
            if (!parseValue(argc, argv, i, option, opt.input, error)) return false;
        } else if (option == "--output-dir") {
            if (!parseValue(argc, argv, i, option, opt.outputDir, error)) return false;
        } else if (option == "--prefix") {
            if (!parseValue(argc, argv, i, option, opt.prefix, error)) return false;
        } else if (option == "--timestamps-csv") {
            if (!parseValue(argc, argv, i, option, opt.timestampsCsv, error)) return false;
        } else if (option == "--detector") {
            if (!parseValue(argc, argv, i, option, opt.detector, error)) return false;
            std::transform(opt.detector.begin(), opt.detector.end(), opt.detector.begin(),
                           [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        } else if (option == "--overlap") {
            if (!parseValue(argc, argv, i, option, value, error) ||
                !parseDouble(value, opt.overlap, option, error))
                return false;
        } else if (option == "--max-features") {
            if (!parseValue(argc, argv, i, option, value, error) ||
                !parseInt(value, opt.maxFeatures, option, error))
                return false;
        } else if (option == "--min-features") {
            if (!parseValue(argc, argv, i, option, value, error) ||
                !parseInt(value, opt.minFeatures, option, error))
                return false;
        } else if (option == "--max-dimension") {
            if (!parseValue(argc, argv, i, option, value, error) ||
                !parseInt(value, opt.maxDimension, option, error))
                return false;
        } else if (option == "--frame-cache") {
            if (!parseValue(argc, argv, i, option, value, error) ||
                !parseInt(value, opt.frameCache, option, error))
                return false;
        } else if (option == "--jpeg-quality") {
            if (!parseValue(argc, argv, i, option, value, error) ||
                !parseInt(value, opt.jpegQuality, option, error))
                return false;
        } else if (option == "--blur-size") {
            if (!parseValue(argc, argv, i, option, value, error) ||
                !parseInt(value, opt.blurSize, option, error))
                return false;
        } else if (option == "--quiet") {
            opt.quiet = true;
        } else {
            error = "unknown option: " + option;
            return false;
        }
    }

    if (opt.input.empty()) {
        error = "--input is required";
        return false;
    }
    if (opt.outputDir.empty()) {
        error = "--output-dir is required";
        return false;
    }
    if (!(opt.overlap > 0.0 && opt.overlap <= 1.0)) {
        error = "--overlap must be in (0, 1]";
        return false;
    }
    if (opt.detector != "SIFT" && opt.detector != "AKAZE" && opt.detector != "ORB") {
        error = "--detector must be SIFT, AKAZE or ORB";
        return false;
    }
    if (opt.maxFeatures < 1 || opt.maxFeatures > 1000000) {
        error = "--max-features must be between 1 and 1000000";
        return false;
    }
    if (opt.minFeatures < 1 || opt.minFeatures > opt.maxFeatures) {
        error = "--min-features must be between 1 and --max-features";
        return false;
    }
    if (opt.maxDimension < 0) {
        error = "--max-dimension must be >= 0";
        return false;
    }
    if (opt.frameCache < 1) {
        error = "--frame-cache must be at least 1";
        return false;
    }
    if (opt.jpegQuality < 1 || opt.jpegQuality > 100) {
        error = "--jpeg-quality must be between 1 and 100";
        return false;
    }
    if (opt.blurSize < 0) {
        error = "--blur-size must be >= 0";
        return false;
    }
    if (opt.blurSize > 0 && opt.blurSize % 2 == 0) {
        error = "--blur-size must be an odd number";
        return false;
    }
    return true;
}

cv::Ptr<cv::Feature2D> createDetector(const std::string& name, int maxFeatures) {
    if (name == "SIFT") {
        // Detect more than the final budget, then spread the budget over a grid.
        return cv::SIFT::create(std::max(maxFeatures * 4, 4000));
    }
    if (name == "AKAZE") {
        return cv::AKAZE::create();
    }
    return cv::ORB::create(std::max(maxFeatures * 2, 2000));
}

std::vector<cv::Point2f> detectKeypoints(cv::Feature2D& detector, const cv::Mat& gray,
                                         size_t maxFeatures) {
    std::vector<cv::KeyPoint> keypoints;
    detector.detect(gray, keypoints);
    if (keypoints.empty()) {
        return {};
    }
    if (keypoints.size() <= maxFeatures) {
        std::vector<cv::Point2f> points;
        points.reserve(keypoints.size());
        for (const cv::KeyPoint& keypoint : keypoints) points.push_back(keypoint.pt);
        return points;
    }

    // Spread the feature budget over a 4x4 grid so overlap is measured over
    // the whole frame and not only over the most textured corner.  This
    // mirrors OpenMVS's per-cell feature caps.
    constexpr int kGrid = 4;
    std::vector<std::vector<cv::KeyPoint>> cells(kGrid * kGrid);
    for (const cv::KeyPoint& keypoint : keypoints) {
        const int cx = std::clamp(
            static_cast<int>(keypoint.pt.x * kGrid / std::max(gray.cols, 1)), 0, kGrid - 1);
        const int cy = std::clamp(
            static_cast<int>(keypoint.pt.y * kGrid / std::max(gray.rows, 1)), 0, kGrid - 1);
        cells[cy * kGrid + cx].push_back(keypoint);
    }

    const size_t quota = std::max<size_t>(1, maxFeatures / (kGrid * kGrid));
    std::vector<cv::KeyPoint> chosen;
    std::vector<cv::KeyPoint> leftovers;
    chosen.reserve(maxFeatures);
    for (auto& cell : cells) {
        std::sort(cell.begin(), cell.end(), [](const cv::KeyPoint& a, const cv::KeyPoint& b) {
            return a.response > b.response;
        });
        const size_t take = std::min(quota, cell.size());
        chosen.insert(chosen.end(), cell.begin(), cell.begin() + static_cast<ptrdiff_t>(take));
        for (size_t i = take; i < cell.size(); ++i) leftovers.push_back(cell[i]);
    }
    if (chosen.size() < maxFeatures) {
        std::sort(leftovers.begin(), leftovers.end(),
                  [](const cv::KeyPoint& a, const cv::KeyPoint& b) {
                      return a.response > b.response;
                  });
        const size_t extra = std::min(maxFeatures - chosen.size(), leftovers.size());
        chosen.insert(chosen.end(), leftovers.begin(),
                      leftovers.begin() + static_cast<ptrdiff_t>(extra));
    }

    std::vector<cv::Point2f> points;
    points.reserve(chosen.size());
    for (const cv::KeyPoint& keypoint : chosen) points.push_back(keypoint.pt);
    return points;
}

double imageSharpness(const cv::Mat& gray) {
    cv::Mat laplacian;
    cv::Laplacian(gray, laplacian, CV_64F, 3);
    cv::Scalar mean;
    cv::Scalar stddev;
    cv::meanStdDev(laplacian, mean, stddev);
    return stddev[0] * stddev[0];
}

double featureOverlap(const std::vector<cv::Point2f>& previous,
                      const std::vector<cv::Point2f>& current,
                      const std::vector<uchar>& status, int width, int height) {
    if (previous.empty()) return 0.0;
    size_t tracked = 0;
    for (size_t i = 0; i < status.size(); ++i) {
        if (!status[i]) continue;
        const cv::Point2f& point = current[i];
        if (point.x >= 0.0F && point.x < width && point.y >= 0.0F && point.y < height) {
            ++tracked;
        }
    }
    return static_cast<double>(tracked) / static_cast<double>(previous.size());
}

double homographyOverlap(const std::vector<cv::Point2f>& previous,
                         const std::vector<cv::Point2f>& current,
                         const std::vector<uchar>& status, int width, int height) {
    std::vector<cv::Point2f> source;
    std::vector<cv::Point2f> destination;
    source.reserve(status.size());
    destination.reserve(status.size());
    for (size_t i = 0; i < status.size(); ++i) {
        if (!status[i]) continue;
        if (current[i].x < 0.0F || current[i].x >= width || current[i].y < 0.0F ||
            current[i].y >= height)
            continue;
        source.push_back(previous[i]);
        destination.push_back(current[i]);
    }
    if (source.size() < 4) return 0.0;

    cv::Mat inlierMask;
    const cv::Mat homography = cv::findHomography(source, destination, cv::RANSAC, 3.0, inlierMask,
                                                  2000, 0.999);
    if (homography.empty() || cv::countNonZero(inlierMask) < 4) return 0.0;

    const std::vector<cv::Point2f> corners = {
        {0.0F, 0.0F},
        {static_cast<float>(width - 1), 0.0F},
        {static_cast<float>(width - 1), static_cast<float>(height - 1)},
        {0.0F, static_cast<float>(height - 1)},
    };

    // Project the previous image corners into the current image.  A valid
    // homography must not cross the line at infinity over the image, so every
    // corner needs the same nonzero homogeneous sign; otherwise the projected
    // quadrilateral is self-intersecting and its intersection area is
    // meaningless (it can even exceed the image area).
    cv::Mat matrix;
    homography.convertTo(matrix, CV_64F);
    const double* m = matrix.ptr<double>();
    int sign = 0;
    std::vector<cv::Point2f> transformed;
    transformed.reserve(corners.size());
    for (const cv::Point2f& corner : corners) {
        const double w = m[6] * corner.x + m[7] * corner.y + m[8];
        if (!std::isfinite(w) || std::abs(w) < 1e-9) return 0.0;
        const int cornerSign = w > 0.0 ? 1 : -1;
        if (sign == 0) {
            sign = cornerSign;
        } else if (cornerSign != sign) {
            return 0.0;
        }
        const double x = (m[0] * corner.x + m[1] * corner.y + m[2]) / w;
        const double y = (m[3] * corner.x + m[4] * corner.y + m[5]) / w;
        if (!std::isfinite(x) || !std::isfinite(y)) return 0.0;
        transformed.emplace_back(static_cast<float>(x), static_cast<float>(y));
    }

    const double intersection = cv::intersectConvexConvex(transformed, corners, cv::noArray());
    if (!(intersection > 0.0)) return 0.0;
    return std::min(1.0, intersection / (static_cast<double>(width) * static_cast<double>(height)));
}

// Small tolerance above the overlap threshold so a frame that is only
// marginally more aligned than the trigger can still win on sharpness.
constexpr double kOverlapMargin = 0.02;

std::optional<size_t> chooseSharpestIndex(const std::deque<CachedFrame>& cache,
                                          double maxOverlap) {
    // Only consider frames that are at least as different from the previous
    // keyframe as the frame that triggered the selection.  Frames with both
    // overlap metrics above maxOverlap are nearly aligned with the previous
    // keyframe: they add little perspective change and make matching harder
    // to turn into a useful baseline.
    //
    // Among the eligible frames start from the newest one, so similar
    // sharpness prefers the most recent (largest baseline) frame, and switch
    // to an older one only when it is clearly sharper (the 5% rule used by
    // OpenMVS).
    std::optional<size_t> best;
    double bestSharpness = 0.0;
    for (size_t i = cache.size(); i-- > 0;) {
        const CachedFrame& frame = cache[i];
        if (frame.ratio > maxOverlap && frame.area > maxOverlap) continue;
        if (!best || frame.sharpness > bestSharpness * 1.05) {
            best = i;
            bestSharpness = frame.sharpness;
        }
    }
    if (!best && !cache.empty()) {
        // The frame that triggered the selection always qualifies; keep a
        // fallback so a degenerate cache can never stall the extraction.
        best = cache.size() - 1;
    }
    return best;
}

std::string paddedFrameName(const std::string& prefix, size_t number) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%06zu", number);
    return prefix + "_" + buffer;
}

class KeyframeWriter {
  public:
    struct SelectedFrame {
        std::string filename;
        uint64_t index = 0;
        double timestamp = 0.0;
        double ratio = 1.0;
        double area = 1.0;
        double sharpness = 0.0;
        size_t features = 0;
    };

    KeyframeWriter(const Options& options, cv::Ptr<cv::Feature2D> detector)
        : options_(options), detector_(std::move(detector)) {
        if (!options_.timestampsCsv.empty()) {
            const std::filesystem::path csvPath(options_.timestampsCsv);
            if (csvPath.has_parent_path()) {
                std::error_code error;
                std::filesystem::create_directories(csvPath.parent_path(), error);
            }
            csv_.open(options_.timestampsCsv);
            if (!csv_) {
                throw std::runtime_error("cannot open CSV file: " + options_.timestampsCsv);
            }
            csv_ << "filename,frame,time,overlap_ratio,overlap_area,sharpness,features\n";
        }
    }

    // Returns true when the frame was written.  A frame with too few features
    // is skipped (and false is returned) without being an error.
    bool write(CachedFrame& frame, std::string& error) {
        const std::vector<cv::Point2f> keypoints =
            detectKeypoints(*detector_, frame.gray, static_cast<size_t>(options_.maxFeatures));
        frame.features = keypoints.size();
        if (keypoints.size() < static_cast<size_t>(options_.minFeatures)) {
            return false;
        }

        SelectedFrame selected;
        selected.filename = paddedFrameName(options_.prefix, selected_.size() + 1) + ".jpg";
        selected.index = frame.index;
        selected.timestamp = frame.timestamp;
        selected.ratio = frame.ratio;
        selected.area = frame.area;
        selected.sharpness = frame.sharpness;
        selected.features = frame.features;

        const std::filesystem::path path =
            std::filesystem::path(options_.outputDir) / selected.filename;
        const std::vector<int> parameters = {cv::IMWRITE_JPEG_QUALITY, options_.jpegQuality};
        if (!cv::imwrite(path.string(), frame.color, parameters)) {
            error = "failed to write " + path.string();
            return false;
        }

        selected_.push_back(selected);
        if (csv_) {
            csv_ << selected.filename << ',' << selected.index << ',' << std::fixed
                 << selected.timestamp << ',' << selected.ratio << ',' << selected.area << ','
                 << selected.sharpness << ',' << selected.features << '\n';
            csv_.flush();
        }
        lastKeypoints_ = keypoints;
        return true;
    }

    const std::vector<cv::Point2f>& lastKeypoints() const { return lastKeypoints_; }
    size_t count() const { return selected_.size(); }
    const SelectedFrame& last() const { return selected_.back(); }

  private:
    const Options& options_;
    cv::Ptr<cv::Feature2D> detector_;
    std::vector<SelectedFrame> selected_;
    std::vector<cv::Point2f> lastKeypoints_;
    std::ofstream csv_;
};

int run(const Options& options) {
    cv::VideoCapture capture(options.input);
    if (!capture.isOpened()) {
        std::cerr << "error: cannot open video: " << options.input << '\n';
        return 1;
    }

    const int frameWidth = static_cast<int>(capture.get(cv::CAP_PROP_FRAME_WIDTH));
    const int frameHeight = static_cast<int>(capture.get(cv::CAP_PROP_FRAME_HEIGHT));
    const double fps = capture.get(cv::CAP_PROP_FPS);
    const int totalFrames = static_cast<int>(capture.get(cv::CAP_PROP_FRAME_COUNT));
    if (frameWidth <= 0 || frameHeight <= 0) {
        std::cerr << "error: invalid video dimensions " << frameWidth << 'x' << frameHeight << '\n';
        return 1;
    }

    double scale = 1.0;
    if (options.maxDimension > 0 && std::max(frameWidth, frameHeight) > options.maxDimension) {
        scale = static_cast<double>(options.maxDimension) / std::max(frameWidth, frameHeight);
    }
    const int outputWidth = std::max(1, static_cast<int>(std::lround(frameWidth * scale)));
    const int outputHeight = std::max(1, static_cast<int>(std::lround(frameHeight * scale)));

    {
        std::error_code error;
        std::filesystem::create_directories(options.outputDir, error);
        if (error) {
            std::cerr << "error: cannot create output directory " << options.outputDir << ": "
                      << error.message() << '\n';
            return 1;
        }
    }

    if (!options.quiet) {
        std::cout << std::filesystem::path(options.input).filename().string() << ": " << frameWidth
                  << 'x' << frameHeight << " @ ";
        if (fps > 0.0) {
            std::cout << std::fixed << std::setprecision(2) << fps << " fps";
        } else {
            std::cout << "unknown fps";
        }
        std::cout << ", " << (totalFrames > 0 ? std::to_string(totalFrames) : "?")
                  << " frames (evaluating every frame) -> " << outputWidth << 'x' << outputHeight
                  << '\n';
    }

    cv::Ptr<cv::Feature2D> detector = createDetector(options.detector, options.maxFeatures);
    KeyframeWriter writer(options, detector);

    std::deque<CachedFrame> cache;
    cv::Mat keyframeGray;
    std::vector<cv::Point2f> keyframePoints;
    std::vector<cv::Point2f> currentPoints;
    uint64_t frameIndex = 0;
    double lastRatio = 1.0;
    double lastArea = 1.0;
    bool fatal = false;

    while (true) {
        cv::Mat frame;
        if (!capture.read(frame) || frame.empty()) break;

        double timestamp = capture.get(cv::CAP_PROP_POS_MSEC) * 1e-3;
        if (!std::isfinite(timestamp) || timestamp <= 0.0) {
            timestamp = fps > 0.0 ? static_cast<double>(frameIndex) / fps
                                  : static_cast<double>(frameIndex);
        }

        cv::Mat resized;
        if (scale != 1.0) {
            cv::resize(frame, resized, cv::Size(outputWidth, outputHeight), 0, 0, cv::INTER_AREA);
        } else {
            resized = frame.clone();
        }
        cv::Mat gray;
        cv::cvtColor(resized, gray, cv::COLOR_BGR2GRAY);
        if (options.blurSize > 0) {
            cv::GaussianBlur(gray, gray, cv::Size(options.blurSize, options.blurSize), 0.0);
        }

        CachedFrame cached;
        cached.index = frameIndex;
        cached.timestamp = timestamp;
        cached.color = resized;
        cached.gray = gray;
        cached.sharpness = imageSharpness(gray);

        bool isKeyframe = false;
        if (keyframePoints.empty() || !keyframeGray.data || currentPoints.empty()) {
            cached.ratio = 1.0;
            cached.area = 1.0;
            isKeyframe = true;
        } else {
            std::vector<uchar> status;
            std::vector<float> error;
            cv::calcOpticalFlowPyrLK(
                keyframeGray, gray, keyframePoints, currentPoints, status, error,
                cv::Size(21, 21), 3,
                cv::TermCriteria(cv::TermCriteria::COUNT | cv::TermCriteria::EPS, 30, 0.01),
                cv::OPTFLOW_USE_INITIAL_FLOW);
            const double ratio =
                featureOverlap(keyframePoints, currentPoints, status, outputWidth, outputHeight);
            const double area = homographyOverlap(keyframePoints, currentPoints, status,
                                                  outputWidth, outputHeight);
            lastRatio = ratio;
            lastArea = area;
            cached.ratio = ratio;
            cached.area = area;
            isKeyframe = ratio < options.overlap || area < options.overlap;
        }

        cache.push_back(std::move(cached));
        while (cache.size() > static_cast<size_t>(options.frameCache)) cache.pop_front();

        if (isKeyframe) {
            // Allow a small margin above the threshold for metric noise, but
            // never pick a frame that is clearly more aligned than the trigger.
            const std::optional<size_t> best =
                chooseSharpestIndex(cache, options.overlap + kOverlapMargin);
            if (!best) break;
            CachedFrame& chosen = cache[*best];
            std::string error;
            const bool written = writer.write(chosen, error);
            if (!error.empty()) {
                std::cerr << "error: " << error << '\n';
                fatal = true;
                break;
            }
            if (written) {
                if (!options.quiet) {
                    const KeyframeWriter::SelectedFrame& selected = writer.last();
                    std::cout << "  keyframe " << writer.count() << ": frame " << selected.index
                              << " (" << std::fixed << std::setprecision(3) << selected.timestamp
                              << "s), overlap " << selected.ratio << '/' << selected.area
                              << ", sharpness " << std::setprecision(1) << selected.sharpness
                              << ", " << selected.features << " features\n";
                }
                keyframePoints = writer.lastKeypoints();
                currentPoints = keyframePoints;
                keyframeGray = chosen.gray;
            } else {
                if (!options.quiet) {
                    std::cout << "  skipping frame " << chosen.index << " (" << std::fixed
                              << std::setprecision(3) << chosen.timestamp << "s): only "
                              << chosen.features << " usable features\n";
                }
                keyframePoints.clear();
                currentPoints.clear();
                keyframeGray.release();
            }
            cache.clear();
        }

        if (!options.quiet && totalFrames > 0 && frameIndex > 0 && frameIndex % 500 == 0) {
            std::cout << "  processed " << frameIndex << '/' << totalFrames << " frames\n"
                      << std::flush;
        }
        ++frameIndex;
    }

    // If the tail of the video was not selected and does not fully overlap the
    // last keyframe, add the sharpest remaining frame (OpenMVS does the same).
    // Frames that are fully aligned with the last keyframe are skipped, so the
    // tail only adds a view when it contributes some perspective change.
    if (!fatal && !cache.empty() && (lastRatio < 0.95 || lastArea < 0.95)) {
        const std::optional<size_t> best = chooseSharpestIndex(cache, 0.95);
        if (best) {
            std::string error;
            const bool written = writer.write(cache[*best], error);
            if (!error.empty()) {
                std::cerr << "error: " << error << '\n';
                fatal = true;
            } else if (written && !options.quiet) {
                const KeyframeWriter::SelectedFrame& selected = writer.last();
                std::cout << "  keyframe " << writer.count() << ": frame " << selected.index
                          << " (" << std::fixed << std::setprecision(3) << selected.timestamp
                          << "s), overlap " << selected.ratio << '/' << selected.area
                          << ", sharpness " << std::setprecision(1) << selected.sharpness << ", "
                          << selected.features << " features\n";
            }
        }
    }

    capture.release();
    if (fatal) return 1;
    if (writer.count() == 0) {
        std::cerr << "error: no usable keyframes found in " << options.input << '\n';
        return 1;
    }
    if (!options.quiet) {
        std::cout << "selected " << writer.count() << " keyframes after evaluating "
                  << frameIndex << " frames\n";
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    Options options;
    std::string error;
    if (!parseOptions(argc, argv, options, error)) {
        std::cerr << "error: " << error << "\n\n";
        printUsage(argv[0]);
        return 2;
    }
    try {
        return run(options);
    } catch (const cv::Exception& exception) {
        std::cerr << "error: OpenCV: " << exception.what() << '\n';
    } catch (const std::exception& exception) {
        std::cerr << "error: " << exception.what() << '\n';
    }
    return 1;
}
