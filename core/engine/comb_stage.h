// The comb canceller on the device: dsp::CombCanceller's four passes, recorded
// into the graph's command buffer, and the thread its arithmetic runs on.
//
// Every frame in flight has its own copy of what the host writes or reads. The
// ring of predictions is one per comb, since a sample is rebuilt from frames
// of the block before; submissions run in order on one queue, and the barrier
// ahead of the passes orders them across command buffers.
//
// THREADS. Everything here but the worker belongs to the graph's recording
// thread. The worker calls CombCanceller::work and touches nothing else.

#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include <vulkan/vulkan.h>

#include "core/dsp/comb_shared.h"
#include "core/error.h"
#include "core/gpu/buffer.h"
#include "core/gpu/context.h"
#include "core/gpu/kernel.h"

namespace revenant::engine {

struct CombStageConfig {
    dsp::SampleRate rate = 0;
    std::uint64_t block_samples = 0;
    std::uint32_t frames_in_flight = 0;
    VkBuffer ring = VK_NULL_HANDLE;
    std::uint32_t ring_mask = 0;
    VkBuffer table = VK_NULL_HANDLE;  // dsp::comb_table, on the device
    std::uint32_t local_size_x = 0;
    // The source waits for the engine, so the engine can wait for the worker.
    bool may_wait = false;
};

class CombStage {
public:
    // Null when the rate is too low for the stage to have channels.
    [[nodiscard]] static Expected<std::unique_ptr<CombStage>> create(
        const gpu::Context& context, const CombStageConfig& config);
    // The device must have finished with every frame.
    ~CombStage();
    CombStage(const CombStage&) = delete;
    CombStage& operator=(const CombStage&) = delete;

    // The furthest the stage can run behind the newest sample, with every comb
    // it has room for.
    [[nodiscard]] static std::uint64_t most_lag(dsp::SampleRate rate);

    // Once the device has finished with `frame`, and at the latest before its
    // next use: hands what it measured to the worker. In the order the frames
    // were planned; a second call for the same use does nothing.
    void read_back(std::uint32_t frame);

    // Plans the passes over the ring, contiguous from `from` and written to
    // `end`, and uploads what they need.
    [[nodiscard]] Expected<dsp::CombStagePlan> plan(std::uint32_t frame, dsp::SampleIndex from,
                                                    dsp::SampleIndex end);
    // Returns the dispatches recorded.
    std::uint32_t record(std::uint32_t frame, VkCommandBuffer commands,
                         const dsp::CombStagePlan& plan);

    [[nodiscard]] dsp::CombCanceller& canceller() { return canceller_; }

private:
    struct Frame;

    CombStage(const gpu::Context& context, const CombStageConfig& config);
    [[nodiscard]] Status prepare();
    [[nodiscard]] Status prepare_taps();
    [[nodiscard]] Status prepare_frames();
    [[nodiscard]] dsp::CombGridParams params_of(const dsp::CombGridPlan& grid) const;
    void run_worker();

    const gpu::Context* context_;
    CombStageConfig config_;
    dsp::CombCanceller canceller_;
    std::uint32_t frame_mask_ = 0;
    std::vector<std::uint32_t> hops_;

    gpu::ComputePipeline channels_;
    gpu::ComputePipeline waveforms_;
    gpu::ComputePipeline predict_;
    gpu::ComputePipeline resynth_;
    std::vector<gpu::Buffer> analysis_;   // by hop
    std::vector<gpu::Buffer> synthesis_;  // by hop
    std::vector<gpu::Buffer> predicted_;  // by slot
    std::vector<Frame> frames_;
    VkDescriptorPool descriptors_ = VK_NULL_HANDLE;

    // Observations handed over, and how many the worker had seen when it last
    // ran out of work.
    std::atomic<std::uint64_t> posted_{0};
    std::atomic<std::uint64_t> worked_{0};
    std::atomic<bool> stop_{false};
    std::uint64_t handed_ = 0;
    std::thread worker_;
};

}  // namespace revenant::engine
