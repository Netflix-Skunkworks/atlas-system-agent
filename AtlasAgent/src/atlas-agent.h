#pragma once

// Declarations shared between the entry point (atlas-agent.cpp) and the three
// mutually-exclusive collector implementations (system-agent.cpp,
// titus-agent.cpp, and k8s-agent.cpp). Only one collector source is compiled per
// build, selected by AGENT_FLAVOR (system|titus|k8s), which maps to one of the
// AGENT_FLAVOR_{SYSTEM,TITUS,K8S} defines (see the top-level CMakeLists.txt).

#include <lib/collectors/nvml/src/gpumetrics.h>
#include <lib/logger/src/logger.h>
#include <thirdparty/spectator-cpp/spectator/registry.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

using atlasagent::Logger;
using atlasagent::Nvml;
using GpuMetrics = atlasagent::GpuMetrics<Nvml>;

// Graceful-shutdown coordination shared by main()'s signal handler (which kills
// it) and the collector loops (which wait on it).
struct terminator
{
    terminator() noexcept = default;

    // returns false if killed:
    template <class R, class P>
    bool wait_for(std::chrono::duration<R, P> const& time)
    {
        if (time.count() <= 0)
        {
            Logger()->warn("waiting for zero ticks!");
            return true;
        }
        std::unique_lock<std::mutex> lock(m);
        return !cv.wait_for(lock, time, [&] { return terminate; });
    }
    void kill()
    {
        std::unique_lock<std::mutex> lock(m);
        terminate = true;
        cv.notify_all();
    }

   private:
    std::condition_variable cv;
    std::mutex m;
    bool terminate = false;
};

extern terminator runner;

// Randomized initial delay (in seconds) to avoid publishing right on a minute
// boundary. Shared by both collector loops.
long initial_polling_delay();

// Times the steps of one 60-second pass, for log_sixty_second_timing().
class StepTimer
{
   public:
    // Records the time since the previous lap, or since construction, as " <name>_ms=<ms>".
    void lap(std::string_view name)
    {
        const auto now = std::chrono::steady_clock::now();
        laps_ +=
            fmt::format(" {}_ms={}", name, std::chrono::duration_cast<std::chrono::milliseconds>(now - last_).count());
        last_ = now;
    }

    const std::string& laps() const noexcept { return laps_; }

   private:
    std::chrono::steady_clock::time_point last_{std::chrono::steady_clock::now()};
    std::string laps_;
};

// Logs one info line per 60-second pass: the whole pass's time (delay, which also counts that pass's
// 1- and 5-second collectors), whether it went over the 60 s budget, how late the next 60-second pass
// already is, and each step's time. While passes run over budget, the next one starts late and the
// 1-second collectors wait behind it.
inline void log_sixty_second_timing(std::string_view flavor, std::chrono::milliseconds delay,
                                    std::chrono::system_clock::time_point next_sixty_second_run, const StepTimer& timer)
{
    const auto overdue =
        std::max(std::chrono::milliseconds::zero(), std::chrono::duration_cast<std::chrono::milliseconds>(
                                                        std::chrono::system_clock::now() - next_sixty_second_run));
    Logger()->info("Published {} metrics (delay={}ms): over_budget={} overdue_ms={}{}", flavor, delay.count(),
                   delay >= std::chrono::seconds(60), overdue.count(), timer.laps());
}

#if defined(AGENT_FLAVOR_TITUS)
void collect_titus_metrics(spectator::Registry* registry, const std::unordered_map<std::string, std::string>& net_tags,
                           const int& max_monitored_services);
#elif defined(AGENT_FLAVOR_K8S)
struct K8sAgentConstants
{
    // The spectatord socket both k8s Registries publish to -- main()'s shared one and PodMonitor's own
    // (which deliberately omits this node's identity tags; see k8s-agent.cpp) -- named once so the two
    // cannot drift apart.
    static constexpr auto SpectatordSocket = "unix:///run/spectatord-notags/spectatord.unix";

    // How many times GpuMetrics::Create() is retried, once per 60-second cycle, after failing at startup. The
    // retry exists because the GPU Operator can load the NVIDIA driver after this agent has started, which
    // would otherwise leave GPU metrics off until the agent restarts. It is capped so that a node with no
    // NVIDIA GPU stops retrying, and logging the failure, after a few minutes.
    static constexpr unsigned int GpuCreateRetries = 3;
};

void collect_k8s_metrics(spectator::Registry* registry, const std::unordered_map<std::string, std::string>& net_tags,
                         const int& max_monitored_services);
#else
void collect_system_metrics(spectator::Registry* registry, const std::unordered_map<std::string, std::string>& net_tags,
                            const int& max_monitored_services);
#endif
