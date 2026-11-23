#pragma once
// ONNX model adapter (roadmap #4). MlModel stays the engine-facing type;
// load() transparently picks the backend:
//
//   *.onnx  -> ONNX Runtime (only when built with HFT_ENABLE_ONNX and the
//              runtime is present; a linear single-output graph is executed
//              through Ort::Session and its first weights/bias are extracted
//              for the online learner + hot-loop scoring)
//   *.json  -> the dependency-free flat JSON loader (always available)
//
// The adapter is header-only so builds without ONNX Runtime link cleanly:
// HFT_HAS_ONNX is defined by CMake when the runtime was found.
#include "ml_strategy.hpp"

#include <string>

#ifdef HFT_HAS_ONNX
#include <onnxruntime_cxx_api.h>
#include <memory>
#endif

namespace hft {

struct OnnxStatus {
    bool    backend_onnx = false; // true when ONNX Runtime executed the graph
    bool    fell_back    = false; // onnx requested but unavailable/unusable
    std::string detail;           // human-readable reason
};

// Load a model from .onnx or .json. `status` is optional.
MlModel load_model(const std::string& path, OnnxStatus* status = nullptr);

// True when this build can execute ONNX graphs.
bool onnx_backend_available();

} // namespace hft