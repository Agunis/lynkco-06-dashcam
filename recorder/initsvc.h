// initsvc.h — init 服务（setprop ctl.*）的唯一入口
//
// 为什么要有这个模块：以前 `setprop ctl.start|stop|restart` 在 dashcamd.cpp 里散成 19 处
// 字符串拼接，引擎的"现在该不该活着"这个判断被摊在 powerOffLoop、/ctl 的 resume/recover/evs_start、
// 开相机零帧重启等 5 个地方。删掉 engineKeepAliveLoop 之后出现的"引擎被停了没人拉回来"的洞，
// 就是这个形状的必然后果 —— 没有任何一处能回答"引擎现在该不该活着"。
//
// 这里只收**进程控制**（查状态 + 起停）。"该不该动"是业务判断，留在调用方。
// `install`/`uninstall` 那种改文件系统的运维动作不属于这里 —— 收进来只会把接口撑宽。
#pragma once

#include <functional>
#include <mutex>
#include <string>

namespace initsvc {

// getprop init.svc.<name> 的取值。kNotLoaded = init 里没有这个服务（rc 没写进去或已删除）
enum class State { kNotLoaded, kRunning, kStarting, kRestarting, kStopped, kOther };

// 执行一条 shell 命令并返回 stdout。由调用方注入（daemon 里就是 runCmd）：
// 模块自己不 fork，宿主机测试时塞一个假的即可。
using ExecFn = std::function<std::string(const std::string&)>;

// 相机引擎服务名：装过 standalone 引擎就是前一个，否则退回厂商 HAL 的 mock
inline constexpr const char* kEngineService = "vendor.dashcam-engine";
inline constexpr const char* kFallbackService = "vendor.evs-hal-mock";

class Ctl {
  public:
    explicit Ctl(ExecFn exec) : exec_(std::move(exec)) {}

    // init.svc.<name> 的原始值（已去行尾空白）；服务没被 init 载入时是空串
    std::string stateText(const std::string& name) const;
    State state(const std::string& name) const;
    // running / starting / restarting 都算"活着"（init 会自己把 starting 推到 running）
    static bool alive(State s);
    // 日志用：把状态变成 init 的同名文本（kNotLoaded -> "not-loaded"）
    static const char* stateName(State s);

    // 返回命令输出（通常为空串）。不抛异常；要确认结果就再查一次 state()
    std::string start(const std::string& name) const;
    std::string stop(const std::string& name) const;
    std::string restart(const std::string& name) const;

    // 相机引擎该用哪个服务名：只解析一次（与老的 evsService() 缓存语义一致），之后跟着进程走
    const std::string& engineService() const;
    State engineState() const { return state(engineService()); }
    std::string startEngine() const { return start(engineService()); }
    std::string stopEngine() const { return stop(engineService()); }
    std::string restartEngine() const { return restart(engineService()); }

  private:
    ExecFn exec_;
    mutable std::mutex mu_;
    mutable std::string engineSvc_;
    mutable bool engineResolved_ = false;
};

}  // namespace initsvc
