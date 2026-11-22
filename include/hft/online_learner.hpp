#pragma once
// Online learning and auto-promotion system for HFT ML strategies.
//
// Features:
//   - ML Online Update: incremental weight refresh using live PnL signals
//   - A/B Auto-Promotion: track performance and promote/winning strategies
//
// Design goals: lock-free for hot path, periodic sync for updates.

#include "hft/ml_strategy.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace hft {

// Performance metrics per engine (thread-safe for hot path)
struct EngineMetrics {
    std::atomic<double> realized_pnl{0.0};
    std::atomic<double> equity_peak{0.0};
    std::atomic<std::uint64_t> trades{0};
    std::atomic<std::uint64_t> entries{0};
    std::atomic<std::uint64_t> fills{0};
    std::atomic<std::uint64_t> rejects{0};
    std::atomic<std::uint64_t> closes{0};

    double sharpe() const {
        // Simplified Sharpe using PnL variance proxy
        return realized_pnl.load() / 1000.0; // proxy
    }

    void on_fill(double pnl) {
        realized_pnl.fetch_add(pnl, std::memory_order_relaxed);
        entries.fetch_add(1, std::memory_order_relaxed);
        fills.fetch_add(1, std::memory_order_relaxed);
    }

    void on_close(double pnl, bool promoted = false) {
        realized_pnl.fetch_add(pnl, std::memory_order_relaxed);
        closes.fetch_add(1, std::memory_order_relaxed);
        if (!promoted) equity_peak.store(std::max(equity_peak.load(), realized_pnl.load()));
    }

    void on_reject() {
        rejects.fetch_add(1, std::memory_order_relaxed);
    }
};

// Online incremental weight update using gradient descent from realized PnL
class OnlineLearner {
public:
    OnlineLearner(double lr = 1e-5, double regularization = 1e-4)
        : learning_rate_(lr), regularization_(regularization) {}

    // Update weights based on prediction error (PnL feedback)
    void update(const MlModel& model, double prediction_error,
                const std::vector<double>& features) {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<double> w = model.w;
        double b = model.b;

        // Gradient: dL/dw = 2 * error * x + reg * w
        for (std::size_t i = 0; i < w.size() && i < features.size(); ++i) {
            double grad = 2.0 * prediction_error * features[i] + regularization_ * w[i];
            w[i] -= learning_rate_ * grad;
        }
        b -= learning_rate_ * 2.0 * prediction_error;

        // Store updated weights
        updated_weights_ = w;
        updated_bias_ = b;
        has_updates_.store(true, std::memory_order_release);
    }

    // Check if there are pending updates
    bool has_updates() const {
        return has_updates_.load(std::memory_order_acquire);
    }

    // Consume updates atomically
    MlModel consume_updates() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!has_updates_.load(std::memory_order_acquire)) return {};
        MlModel m;
        m.w = updated_weights_;
        m.b = updated_bias_;
        m.threshold = 1.0;
        has_updates_.store(false, std::memory_order_release);
        return m;
    }

    // Save updated model to file
    bool save(const std::string& path, const MlModel& updated) {
        std::ofstream f(path);
        if (!f) return false;
        f << "{\n";
        for (std::size_t i = 0; i < updated.w.size(); ++i) {
            f << "  \"w" << i << "\": " << updated.w[i];
            if (i + 1 < updated.w.size()) f << ",";
            f << "\n";
        }
        f << "  \"b\": " << updated.b << ",\n";
        f << "  \"threshold\": " << updated.threshold << "\n";
        f << "}\n";
        return true;
    }

private:
    mutable std::mutex mutex_;
    std::atomic<bool> has_updates_{false};
    std::vector<double> updated_weights_;
    double updated_bias_ = 0.0;
    double learning_rate_;
    double regularization_;
};

// A/B auto-promotion controller
class AutoPromoter {
public:
    struct PromotionResult {
        bool promoted = false;
        std::string winner;
        std::string loser;
        double win_rate = 0.0;
    };

    AutoPromoter(int window_size = 100, double min_pnl_threshold = 0.0)
        : window_size_(window_size), min_pnl_threshold_(min_pnl_threshold) {}

    // Register engine metrics for tracking
    void register_engine(const std::string& engine_key, EngineMetrics* metrics) {
        std::lock_guard<std::mutex> lock(mutex_);
        engines_[engine_key] = metrics;
    }

    // Update with latest PnL and check for promotion opportunity
    PromotionResult step(const std::string& symbol,
                         const std::map<std::string, double>& engine_pnls,
                         const std::map<std::string, double>& win_rates) {
        PromotionResult result;

        std::lock_guard<std::mutex> lock(mutex_);

        // Track PnL history for each engine
        for (const auto& kv : engine_pnls) {
            const auto& key = kv.first;
            double pnl = kv.second;
            auto it = engines_.find(key);
            if (it == engines_.end()) continue;
            pnl_history_[key].push_back(pnl);
            if (pnl_history_[key].size() > static_cast<std::size_t>(window_size_)) {
                pnl_history_[key].erase(pnl_history_[key].begin());
            }
            win_rate_history_[key].push_back(win_rates.count(key) ? win_rates.at(key) : 0.0);
        }

        // Find best and worst performers
        std::string best, worst;
        double best_pnl = -1e9, worst_pnl = 1e9;
        double best_win = 0.0;

        for (const auto& kv : pnl_history_) {
            const auto& key = kv.first;
            const auto& history = kv.second;
            if (history.size() < static_cast<std::size_t>(window_size_) / 2) continue;
            double avg_pnl = 0.0;
            for (double p : history) avg_pnl += p;
            avg_pnl /= history.size();
            if (avg_pnl > best_pnl) {
                best_pnl = avg_pnl;
                best = key;
                best_win = win_rates.count(key) ? win_rates.at(key) : 0.0;
            }
            if (avg_pnl < worst_pnl) {
                worst_pnl = avg_pnl;
                worst = key;
            }
        }

        // Promotion logic: best > threshold and worse enough
        if (!best.empty() && best_pnl > min_pnl_threshold_ && best != worst) {
            result.promoted = true;
            result.winner = best;
            result.loser = worst;
            result.win_rate = best_win;
        }

        return result;
    }

    // Get current best engine for a symbol
    std::string current_best(const std::string& symbol) const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::string best_key;
        double best_pnl = -1e9;
        for (const auto& kv : pnl_history_) {
            const auto& key = kv.first;
            const auto& history = kv.second;
            if (history.size() < 10) continue;
            double avg = 0;
            for (double p : history) avg += p;
            avg /= history.size();
            if (avg > best_pnl) {
                best_pnl = avg;
                best_key = key;
            }
        }
        return best_key;
    }

    // Reset history (e.g., daily)
    void reset() {
        std::lock_guard<std::mutex> lock(mutex_);
        pnl_history_.clear();
        win_rate_history_.clear();
    }

private:
    mutable std::mutex mutex_;
    int window_size_;
    double min_pnl_threshold_;

    std::map<std::string, EngineMetrics*> engines_;
    std::map<std::string, std::vector<double>> pnl_history_;
    std::map<std::string, std::vector<double>> win_rate_history_;
};

// ML model checkpoint manager (periodic save for recovery)
class ModelCheckpoint {
public:
    ModelCheckpoint(const std::string& dir, std::chrono::seconds interval)
        : dir_(dir), interval_(interval), last_save_(std::chrono::steady_clock::now()) {}

    // Check if checkpoint is due and save if needed. The first call always
    // saves (startup snapshot); afterwards the interval gates it.
    bool maybe_checkpoint(const MlModel& model, const std::string& base_name) {
        std::lock_guard<std::mutex> lock(save_mutex_);
        auto now = std::chrono::steady_clock::now();
        if (!first_call_ && now - last_save_ < interval_) return false;
        first_call_ = false;

        std::string path = dir_ + "/" + base_name + ".json";
        std::ofstream f(path);
        if (!f) return false;

        f << "{\n";
        for (std::size_t i = 0; i < model.w.size(); ++i) {
            f << "  \"w" << i << "\": " << model.w[i];
            if (i + 1 < model.w.size()) f << ",";
            f << "\n";
        }
        f << "  \"b\": " << model.b << ",\n";
        f << "  \"threshold\": " << model.threshold << "\n";
        f << "}\n";

        last_save_ = now;
        return true;
    }

    // Force immediate save
    bool save_now(const MlModel& model, const std::string& base_name) {
        std::lock_guard<std::mutex> lock(save_mutex_);
        std::string path = dir_ + "/" + base_name + ".json";
        std::ofstream f(path);
        if (!f) return false;

        f << "{\n";
        for (std::size_t i = 0; i < model.w.size(); ++i) {
            f << "  \"w" << i << "\": " << model.w[i];
            if (i + 1 < model.w.size()) f << ",";
            f << "\n";
        }
        f << "  \"b\": " << model.b << ",\n";
        f << "  \"threshold\": " << model.threshold << "\n";
        f << "}\n";

        last_save_ = std::chrono::steady_clock::now();
        return true;
    }

    void reset_timer() {
        std::lock_guard<std::mutex> lock(save_mutex_);
        last_save_ = std::chrono::steady_clock::now() - interval_; // due now
    }

private:
    std::string dir_;
    std::chrono::seconds interval_;
    std::chrono::steady_clock::time_point last_save_;
    bool first_call_ = true;
    std::mutex save_mutex_;
};

} // namespace hft