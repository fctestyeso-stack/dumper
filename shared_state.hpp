#pragma once
#include <atomic>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// State shared between the worker thread (finder/dumper) and the on-screen panel.
namespace shared {

struct State {
    std::mutex m;
    std::string phase = "starting";
    std::string outDir;
    std::vector<std::pair<std::string, std::string>> offsets;  // key, value
    std::atomic<bool> runRequested{false};
};

inline State& state() {
    static State s;
    return s;
}

inline void setPhase(const std::string& p) {
    std::lock_guard<std::mutex> g(state().m);
    state().phase = p;
}

}  // namespace shared
