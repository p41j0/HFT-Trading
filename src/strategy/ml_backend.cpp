#include "hft/ml_backend.hpp"

#include <cstdio>
#include <algorithm>
#include <array>
#include <filesystem>
#include <vector>

namespace hft {

namespace {

bool ends_with(const std::string& s, const char* suffix) {
    const std::string suf(suffix);
    return s.size() >= suf.size() &&
           s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}

#ifdef HFT_HAS_ONNX
// Extract a linear model (w, b) from an ONNX graph by running the session on
// unit basis vectors: f(e_i) - f(0) = w_i and f(0) = b. This keeps the
// engine's online learner and hot-loop scorer intact while still using the
// real ONNX execution path for inference parity checks.
bool extract_linear_onnx(const std::string& path, MlModel& model,
                         std::string& err) {
    try {
        Ort::Env env(ORT_LOGGING_LEVEL_WARNING, "hft_onnx");
        Ort::SessionOptions opts;
        opts.SetIntraOpNumThreads(1);
        opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        Ort::Session session(env, path.c_str(), opts);
        if (session.GetInputCount() < 1 || session.GetOutputCount() < 1) {
            err = "graph has no input/output";
            return false;
        }
        Ort::AllocatorWithDefaultOptions alloc;
        const auto in_name_ptr = session.GetInputNameAllocated(0, alloc);
        const auto out_name_ptr = session.GetOutputNameAllocated(0, alloc);
        const char* in_name = in_name_ptr.get();
        const char* out_name = out_name_ptr.get();
        const auto in_shape = session.GetInputTypeInfo(0)
                                  .GetTensorTypeAndShapeInfo()
                                  .GetShape();
        long long dim = -1;
        for (long long d : in_shape)
            if (d > 0) dim = d;
        if (dim <= 0 || dim > 64) {
            err = "unsupported input shape (need fixed 1xN)";
            return false;
        }
        const Ort::MemoryInfo mem =
            Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        std::vector<float> buf(static_cast<std::size_t>(dim), 0.0f);
        const std::array<int64_t, 2> shape{1, dim};
        const auto run = [&](const std::vector<float>& in, float& out) {
            Ort::Value tensor = Ort::Value::CreateTensor<float>(
                mem, const_cast<float*>(in.data()), in.size(), shape.data(),
                shape.size());
            const char* ins[] = {in_name};
            const char* outs[] = {out_name};
            auto res = session.Run(Ort::RunOptions{nullptr}, ins, &tensor, 1,
                                   outs, 1);
            if (res.empty() || !res[0].IsTensor()) return false;
            out = res[0].GetTensorData<float>()[0];
            return true;
        };
        float base = 0.0f;
        if (!run(buf, base)) {
            err = "inference failed on zero vector";
            return false;
        }
        model.w.assign(static_cast<std::size_t>(dim), 0.0);
        model.b = static_cast<double>(base);
        for (long long i = 0; i < dim; ++i) {
            std::fill(buf.begin(), buf.end(), 0.0f);
            buf[static_cast<std::size_t>(i)] = 1.0f;
            float out = 0.0f;
            if (!run(buf, out)) {
                err = "inference failed on basis vector";
                return false;
            }
            model.w[static_cast<std::size_t>(i)] =
                static_cast<double>(out - base);
        }
        model.threshold = 1.0; // graph-level threshold is JSON-only metadata
        return model.valid();
    } catch (const std::exception& e) {
        err = e.what();
        return false;
    }
}
#endif

} // namespace

bool onnx_backend_available() {
#ifdef HFT_HAS_ONNX
    return true;
#else
    return false;
#endif
}

MlModel load_model(const std::string& path, OnnxStatus* status) {
    OnnxStatus st{};
    MlModel model;

    if (ends_with(path, ".onnx")) {
#ifdef HFT_HAS_ONNX
        std::string err;
        if (extract_linear_onnx(path, model, err)) {
            st.backend_onnx = true;
            st.detail = "onnxruntime linear extraction OK";
            std::printf("ml: ONNX model loaded (%s, %zu features)\n",
                        path.c_str(), model.w.size());
        } else {
            st.fell_back = true;
            st.detail = "onnx load failed: " + err;
        }
#else
        st.fell_back = true;
        st.detail = "build has no ONNX Runtime (HFT_ENABLE_ONNX off)";
#endif
        if (model.valid()) {
            if (status != nullptr) *status = st;
            return model;
        }
        // fall back to a sibling JSON model next to the .onnx file
        std::string alt = path;
        alt.replace(alt.size() - 5, 5, ".json");
        std::error_code ec;
        if (std::filesystem::exists(alt, ec)) {
            model = MlModel::load_file(alt);
            st.fell_back = true;
            st.detail += " | used " + alt;
            if (status != nullptr) *status = st;
            return model;
        }
        st.fell_back = true;
        if (st.detail.empty()) st.detail = "no usable model";
        if (status != nullptr) *status = st;
        return model;
    }

    model = MlModel::load_file(path);
    st.detail = model.valid() ? "flat JSON model" : "JSON model invalid";
    if (status != nullptr) *status = st;
    return model;
}

} // namespace hft