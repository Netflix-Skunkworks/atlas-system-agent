// K8s-agent metric collection. Compiled only when AGENT_FLAVOR=k8s
// (AGENT_FLAVOR_K8S is defined; see AtlasAgent/CMakeLists.txt). The system-agent
// and titus-agent equivalents live in system-agent.cpp / titus-agent.cpp; shared
// helpers are declared in atlas-agent.h.

#include "atlas-agent.h"

#include <lib/collectors/amd_smi/gpumetrics.h>
#include <lib/collectors/aws/src/aws.h>
#include <lib/collectors/cpu_freq/src/cpu_freq.h>
#include <lib/collectors/dcgm/src/dcgm_stats.h>
#include <lib/collectors/disk/src/disk.h>
#include <lib/collectors/ebs/src/ebs.h>
#include <lib/collectors/ethtool/src/ethtool.h>
#include <lib/collectors/ntp/src/ntp.h>
#include <lib/collectors/perf_metrics/src/perf_metrics.h>
#include <lib/collectors/perfspect/src/perfspect.h>
#include <lib/collectors/pod_monitor/src/pod_monitor.h>
#include <lib/collectors/pressure_stall/src/pressure_stall.h>
#include <lib/collectors/proc/src/proc.h>
#include <lib/util/src/util.h>

#include <fmt/chrono.h>

#include <optional>
#include <regex>
#include <unordered_set>
#include <vector>

using spectator::Config;
using spectator::Registry;
using spectator::WriterConfig;

static void gather_peak_system_metrics(atlasagent::Proc* proc, const bool fiveSecondMetricsEnabled,
                                       const bool sixtySecondMetricsEnabled)
{
    proc->CpuStats(fiveSecondMetricsEnabled, sixtySecondMetricsEnabled);
}

static void gather_scaling_metrics(atlasagent::CpuFreq* cpufreq) { cpufreq->Stats(); }

static void gather_slow_system_metrics(atlasagent::Proc* proc, atlasagent::Disk* disk, atlasagent::Ethtool* ethtool,
                                       atlasagent::Ntp<>* ntp, atlasagent::PressureStall* pressureStall,
                                       atlasagent::Aws* aws)
{
    aws->collect();
    disk->disk_stats();
    ethtool->collect();
    ntp->collect();
    pressureStall->collect();
    proc->CollectSystem();
}

void collect_k8s_metrics(Registry* registry, const std::unordered_map<std::string, std::string>& net_tags,
                         const int& max_monitored_services)
{
    atlasagent::Aws aws{registry};
    atlasagent::CpuFreq cpufreq{registry};
    atlasagent::Disk disk{registry, ""};
    atlasagent::Ethtool ethtool{registry, net_tags};
    atlasagent::Ntp<> ntp{registry};
    atlasagent::PerfMetrics perf_metrics{registry, ""};

    // PodMonitor gets its own Registry, deliberately NOT the shared `registry` above: it tags every
    // metric itself, per pod/container, from that pod's own annotations (see ResolvePodTags in
    // pod_tag_resolver.cpp). Merging this node's common_tags (nf.app/nf.node/etc. from
    // get_common_tags() in atlas-agent.cpp's main()) onto those would stamp the node's identity on
    // every pod's metrics, colliding with the per-pod identity PodMonitor exists to attach.
    // Declared here rather than threaded down from main() because PodMonitor is the only collector
    // that must not carry the node's identity. Same spectatord socket, so metrics from both
    // registries still land in the same place.
    // A separate Registry is not enough on its own: Config adds nf.container and nf.process from this
    // agent's environment when their variables are set (Compute setting them on the node would be a
    // mistake; see main() in atlas-agent.cpp), and those win over per-meter tags, so they would
    // overwrite the per-container nf.container that TrackedPodRegistry sets and merge each pod's
    // containers into one series. includeEnvTags=false keeps them out, as it does for the node registry.
    std::unordered_map<std::string, std::string> common_tags{{"metric-type", "pod-container"}};
    Config pod_monitor_config(WriterConfig(K8sAgentConstants::SpectatordSocket), common_tags, false);
    Registry pod_monitor_registry(pod_monitor_config);
    atlasagent::PodMonitor podMonitor{&pod_monitor_registry};

    atlasagent::PressureStall pressureStall{registry};
    atlasagent::Proc proc{registry, net_tags};

    auto gpu = GpuMetrics::Create(registry);
    // Retries left for the Create() above, spent in the 60-second block below when it failed.
    unsigned int gpuCreateRetries = K8sAgentConstants::GpuCreateRetries;
    auto gpuDCGM = GpuMetricsDCGM::Create(registry);
    auto perfspectMetrics = Perfspect::Create(registry);
    auto ebsMetrics = EBSCollector::Create(registry);
    auto gpuAMD = atlasagent::GpuMetricsAMD::Create(registry);

    // Initial polling delay, to prevent publishing too close to a minute boundary
    auto delay = initial_polling_delay();
    Logger()->info("Initial polling delay is {}s", delay);
    if (delay > 0)
    {
        runner.wait_for(std::chrono::seconds(delay));
    }

    // The first call to this gather function takes ~100ms, so it must be
    // done before we start calculating times to wait for peak metrics
    gather_slow_system_metrics(&proc, &disk, &ethtool, &ntp, &pressureStall, &aws);
    Logger()->info("Published slow system metrics (first iteration)");

    // Prime the pod snapshot before the first emission. Refresh is explicit so a failed identity or
    // cgroup probe suspends every pod metric before any cadence-driven collector runs.
    static_cast<void>(podMonitor.Refresh());
    podMonitor.CollectMemoryStats();

    auto now = std::chrono::system_clock::now();
    auto next_run = now;
    auto next_sixty_second_run = now + std::chrono::seconds(60);
    auto next_five_second_run = now + std::chrono::seconds(5);
    auto gpu_sampler = GpuMetrics::StartPolling(gpu);  // joins before gpu is destroyed
    std::chrono::nanoseconds time_to_sleep;

    do
    {
        auto start = std::chrono::system_clock::now();
        bool fiveSecondMetricsEnabled = (start >= next_five_second_run);
        bool sixtySecondMetricsEnabled = (start >= next_sixty_second_run);

        // Refresh before every pod emission on the 60-second boundary. This makes a failed identity
        // check fail closed for CPU and I/O in the same cycle, rather than after they emit once.
        if (sixtySecondMetricsEnabled)
        {
            static_cast<void>(podMonitor.Refresh());
        }

        // Gather one second metrics
        // Proc has been modified to optionally gather 5 second and 60 second metrics during this call
        // This prevents having to read proc/stat multiple times if both 5 and 60 second metrics are enabled
        gather_peak_system_metrics(&proc, fiveSecondMetricsEnabled, sixtySecondMetricsEnabled);
        gather_scaling_metrics(&cpufreq);
        podMonitor.CollectCpuStats(fiveSecondMetricsEnabled, sixtySecondMetricsEnabled);

        // If it's time to gather the 5 second metrics
        if (fiveSecondMetricsEnabled == true)
        {
            Logger()->debug("Gathering 5 second metrics");
            Perfspect::Collect(perfspectMetrics);
            podMonitor.CollectIOStats();
            next_five_second_run += std::chrono::seconds(5);
        }

        // If it's time to gather the 60 second metrics
        if (sixtySecondMetricsEnabled == true)
        {
            Logger()->debug("Gathering 60 second metrics");
            StepTimer timer;
            gather_slow_system_metrics(&proc, &disk, &ethtool, &ntp, &pressureStall, &aws);
            timer.lap("slow_system");
            perf_metrics.collect();
            timer.lap("perf");
            // The GPU Operator can load the NVIDIA driver after this agent starts, so a failed startup
            // Create() is retried here until it succeeds or the retries are spent. Without this, GPU
            // metrics would stay off until the agent restarts.
            GpuMetrics::RetryCreate(gpu, registry, gpuCreateRetries);
            if (!gpu_sampler.joinable())
            {
                gpu_sampler = GpuMetrics::StartPolling(gpu);
            }
            GpuMetrics::Collect(gpu);
            timer.lap("nvidia");
            atlasagent::GpuMetricsAMD::Collect(gpuAMD);
            timer.lap("amd");
            GpuMetricsDCGM::Collect(gpuDCGM);
            timer.lap("dcgm");
            EBSCollector::Collect(ebsMetrics);
            timer.lap("ebs");
            podMonitor.CollectMemoryStats();
            timer.lap("pod_memory");

            auto elapsed =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now() - start);
            next_sixty_second_run += std::chrono::seconds(60);
            log_sixty_second_timing("k8s", elapsed, next_sixty_second_run, timer);
        }

        next_run += std::chrono::seconds(1);
        time_to_sleep = next_run - std::chrono::system_clock::now();
    } while (runner.wait_for(time_to_sleep));
}
