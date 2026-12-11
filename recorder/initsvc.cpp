#include "initsvc.h"

namespace initsvc {
namespace {

std::string trimTail(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) {
        s.pop_back();
    }
    return s;
}

std::string runCtl(const ExecFn& exec, const char* verb, const std::string& name) {
    return exec("setprop ctl." + std::string(verb) + " " + name + " 2>&1");
}

}  // namespace

std::string Ctl::stateText(const std::string& name) const {
    return trimTail(exec_("getprop init.svc." + name + " 2>/dev/null"));
}

State Ctl::state(const std::string& name) const {
    const std::string t = stateText(name);
    if (t.empty()) return State::kNotLoaded;
    if (t == "running") return State::kRunning;
    if (t == "starting") return State::kStarting;
    if (t == "restarting") return State::kRestarting;
    if (t == "stopped") return State::kStopped;
    return State::kOther;
}

bool Ctl::alive(State s) {
    return s == State::kRunning || s == State::kStarting || s == State::kRestarting;
}

const char* Ctl::stateName(State s) {
    switch (s) {
        case State::kRunning: return "running";
        case State::kStarting: return "starting";
        case State::kRestarting: return "restarting";
        case State::kStopped: return "stopped";
        case State::kNotLoaded: return "not-loaded";
        default: return "other";
    }
}

std::string Ctl::start(const std::string& name) const { return runCtl(exec_, "start", name); }
std::string Ctl::stop(const std::string& name) const { return runCtl(exec_, "stop", name); }
std::string Ctl::restart(const std::string& name) const { return runCtl(exec_, "restart", name); }

const std::string& Ctl::engineService() const {
    std::lock_guard<std::mutex> lk(mu_);
    if (!engineResolved_) {
        // 服务名存在 = 装过独立引擎；不存在（没装或已还原原厂）= 用厂商 HAL 的 mock。
        // 返回值只在这里写一次，之后是只读的，所以把引用交出去是安全的。
        engineResolved_ = true;
        engineSvc_ = stateText(kEngineService).empty() ? kFallbackService : kEngineService;
    }
    return engineSvc_;
}

}  // namespace initsvc
