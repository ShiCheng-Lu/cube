#include "tracking/face-detector.hpp"

#include <tensorflow/lite/interpreter.h>
#include <tensorflow/lite/interpreter_builder.h>
#include <tensorflow/lite/kernels/register.h>
#include <tensorflow/lite/model_builder.h>

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace {

// How BlazeFace short range was trained, from MediaPipe's face detection graph
// (SsdAnchorsCalculator and TensorsToDetectionsCalculator options)
constexpr std::array<int, 4> kStrides{8, 16, 16, 16};
constexpr int kAnchorCount = 896;
constexpr int kValuesPerAnchor = 4 + 2 * Face::KeypointCount;   // box x, y, w, h, then x, y per keypoint
constexpr float kScoreClip = 100.0f;

/// the anchors' centers, 0..1 across the model's input. Layers with the same
/// stride share one grid, with two anchors per layer in each cell; the box
/// sizes are relative to the input, not scaled by the anchors.
std::vector<glm::vec2> makeAnchors(int inputSize) {
    std::vector<glm::vec2> anchors;
    for (size_t layer = 0; layer < kStrides.size();) {
        int perCell = 0;
        size_t last = layer;
        while (last < kStrides.size() && kStrides[last] == kStrides[layer]) {
            perCell += 2;
            ++last;
        }
        int cells = (inputSize + kStrides[layer] - 1) / kStrides[layer];
        for (int y = 0; y < cells; ++y) {
            for (int x = 0; x < cells; ++x) {
                for (int a = 0; a < perCell; ++a) {
                    anchors.emplace_back((float(x) + 0.5f) / float(cells), (float(y) + 0.5f) / float(cells));
                }
            }
        }
        layer = last;
    }
    return anchors;
}

float overlap(const Face& a, const Face& b) {   // intersection over union
    glm::vec2 lo = glm::max(a.min, b.min);
    glm::vec2 hi = glm::min(a.max, b.max);
    glm::vec2 inside = glm::max(hi - lo, glm::vec2(0.0f));
    float intersection = inside.x * inside.y;
    glm::vec2 sa = a.max - a.min, sb = b.max - b.min;
    float united = sa.x * sa.y + sb.x * sb.y - intersection;
    return united > 0.0f ? intersection / united : 0.0f;
}

} // namespace

struct FaceDetector::Impl {
    std::unique_ptr<tflite::FlatBufferModel> model;
    std::unique_ptr<tflite::Interpreter> interpreter;
    int inputSize = 0;
    int boxesOutput = -1;    // index into interpreter->outputs(): 1 x 896 x 16
    int scoresOutput = -1;   // 1 x 896 x 1
    std::vector<glm::vec2> anchors;
    float minScore = 0.5f;
    float minSuppression = 0.3f;
};

FaceDetector::FaceDetector(const std::filesystem::path& modelPath, float minScore, float minSuppression,
                           int threads)
    : impl_(std::make_unique<Impl>()) {
    Impl& d = *impl_;
    d.minScore = minScore;
    d.minSuppression = minSuppression;

    d.model = tflite::FlatBufferModel::BuildFromFile(modelPath.string().c_str());
    if (!d.model) throw std::runtime_error("can't load the face model " + modelPath.string());
    tflite::ops::builtin::BuiltinOpResolver resolver;   // with XNNPACK applied by default
    tflite::InterpreterBuilder builder(*d.model, resolver);
    builder.SetNumThreads(threads);
    if (builder(&d.interpreter) != kTfLiteOk || !d.interpreter) {
        throw std::runtime_error("can't make a TensorFlow Lite interpreter for the face model");
    }
    if (d.interpreter->AllocateTensors() != kTfLiteOk) throw std::runtime_error("can't allocate the face model's tensors");

    const TfLiteTensor* input = d.interpreter->input_tensor(0);
    if (input->type != kTfLiteFloat32 || input->dims->size != 4 || input->dims->data[1] != input->dims->data[2] ||
        input->dims->data[3] != 3) {
        throw std::runtime_error("the face model doesn't take a square float RGB picture");
    }
    d.inputSize = input->dims->data[1];
    for (size_t i = 0; i < d.interpreter->outputs().size(); ++i) {
        const TfLiteTensor* output = d.interpreter->output_tensor(i);
        if (output->type != kTfLiteFloat32 || output->dims->size != 3 || output->dims->data[1] != kAnchorCount) continue;
        if (output->dims->data[2] == kValuesPerAnchor) d.boxesOutput = int(i);
        if (output->dims->data[2] == 1) d.scoresOutput = int(i);
    }
    d.anchors = makeAnchors(d.inputSize);
    if (d.boxesOutput < 0 || d.scoresOutput < 0 || d.anchors.size() != size_t(kAnchorCount)) {
        throw std::runtime_error("the face model isn't BlazeFace short range");
    }
}

FaceDetector::~FaceDetector() = default;

std::vector<Face> FaceDetector::detect(const uint8_t* pixels, glm::uvec2 size, uint32_t stride) {
    return detect(pixels, size, stride, glm::vec4(0.0f, 0.0f, float(size.x), float(size.y)));
}

std::vector<Face> FaceDetector::detect(const uint8_t* pixels, glm::uvec2 size, uint32_t stride, glm::vec4 region) {
    Impl& d = *impl_;
    const int n = d.inputSize;

    // Letterbox the region: scaled keeping its shape, centered, black around it
    // and wherever it reaches past the picture. Each input pixel is the average
    // of the picture's pixels it covers (at least one).
    glm::vec2 origin(region.x, region.y);
    glm::vec2 extent(region.z, region.w);
    float scale = glm::min(float(n) / extent.x, float(n) / extent.y);   // input pixels per picture pixel
    glm::vec2 pad = (glm::vec2(float(n)) - extent * scale) * 0.5f;
    // Per input column (then row): the picture's pixels it averages, [first, end); empty for black
    auto spans = [&](float o, float p, float picture) {
        std::vector<glm::ivec2> result(size_t(n), glm::ivec2(0));
        for (int i = 0; i < n; ++i) {
            float middle = float(i) + 0.5f;
            if (middle < p || middle > float(n) - p) continue;   // the letterbox border
            int first = int(std::floor(o + (float(i) - p) / scale));
            int end = glm::max(int(std::floor(o + (float(i + 1) - p) / scale)), first + 1);
            first = glm::clamp(first, 0, int(picture));
            end = glm::clamp(end, 0, int(picture));
            result[size_t(i)] = {first, end};
        }
        return result;
    };
    std::vector<glm::ivec2> columns = spans(origin.x, pad.x, float(size.x));
    std::vector<glm::ivec2> rows = spans(origin.y, pad.y, float(size.y));

    float* input = d.interpreter->typed_input_tensor<float>(0);
    for (int y = 0; y < n; ++y) {
        glm::ivec2 row = rows[size_t(y)];
        for (int x = 0; x < n; ++x, input += 3) {
            glm::ivec2 column = columns[size_t(x)];
            if (row.x >= row.y || column.x >= column.y) {
                input[0] = input[1] = input[2] = -1.0f;   // black
                continue;
            }
            uint32_t b = 0, g = 0, r = 0;
            for (int sy = row.x; sy < row.y; ++sy) {
                const uint8_t* p = pixels + size_t(sy) * stride + size_t(column.x) * 4;
                for (int sx = column.x; sx < column.y; ++sx, p += 4) {
                    b += p[0];
                    g += p[1];
                    r += p[2];
                }
            }
            float toRange = 2.0f / (255.0f * float((column.y - column.x) * (row.y - row.x)));   // average, then -1..1
            input[0] = float(r) * toRange - 1.0f;
            input[1] = float(g) * toRange - 1.0f;
            input[2] = float(b) * toRange - 1.0f;
        }
    }

    if (d.interpreter->Invoke() != kTfLiteOk) throw std::runtime_error("face model failed to run");
    const float* boxes = d.interpreter->typed_output_tensor<float>(d.boxesOutput);
    const float* scores = d.interpreter->typed_output_tensor<float>(d.scoresOutput);

    // Decode the anchors that found a face: the model gives offsets from the
    // anchor in input pixels; turned back into the picture's pixels
    auto toPicture = [&](glm::vec2 inputPixels) { return origin + (inputPixels - pad) / scale; };
    std::vector<Face> found;
    for (int a = 0; a < kAnchorCount; ++a) {
        float score = 1.0f / (1.0f + std::exp(-glm::clamp(scores[a], -kScoreClip, kScoreClip)));
        if (score < d.minScore) continue;
        const float* v = boxes + size_t(a) * kValuesPerAnchor;
        glm::vec2 anchor = d.anchors[size_t(a)] * float(n);
        glm::vec2 center = anchor + glm::vec2(v[0], v[1]);
        glm::vec2 half = glm::vec2(v[2], v[3]) * 0.5f;
        Face face;
        face.min = toPicture(center - half);
        face.max = toPicture(center + half);
        for (int k = 0; k < Face::KeypointCount; ++k) {
            face.keypoints[size_t(k)] = toPicture(anchor + glm::vec2(v[4 + 2 * k], v[5 + 2 * k]));
        }
        face.score = score;
        found.push_back(face);
    }

    // Weighted non-maximum suppression, as MediaPipe does it: the best
    // remaining find and every find overlapping it become one face, their
    // boxes and keypoints averaged by score, keeping the best score
    std::sort(found.begin(), found.end(), [](const Face& a, const Face& b) { return a.score > b.score; });
    std::vector<Face> faces;
    std::vector<bool> used(found.size(), false);
    for (size_t i = 0; i < found.size(); ++i) {
        if (used[i]) continue;
        Face merged{};
        float total = 0.0f;
        for (size_t j = i; j < found.size(); ++j) {
            if (used[j] || (j != i && overlap(found[i], found[j]) <= d.minSuppression)) continue;
            used[j] = true;
            float w = found[j].score;
            merged.min += found[j].min * w;
            merged.max += found[j].max * w;
            for (size_t k = 0; k < merged.keypoints.size(); ++k) merged.keypoints[k] += found[j].keypoints[k] * w;
            total += w;
        }
        merged.min /= total;
        merged.max /= total;
        for (glm::vec2& k : merged.keypoints) k /= total;
        merged.score = found[i].score;
        faces.push_back(merged);
    }
    return faces;
}
