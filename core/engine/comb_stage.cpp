#include "core/engine/comb_stage.h"

#include <algorithm>
#include <array>
#include <bit>
#include <format>
#include <span>
#include <utility>

#include "core/engine/record_util.h"
#include "core/gpu/shaders.h"

namespace revenant::engine {
namespace {

constexpr VkBufferUsageFlags kDevice = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                       VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
constexpr VkBufferUsageFlags kUpload = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
constexpr VkBufferUsageFlags kReadback =
    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

constexpr VkDeviceSize kComplexBytes = sizeof(dsp::Complex32);
constexpr VkDeviceSize kToneBytes = dsp::kCombGridLines * sizeof(dsp::CombTone);
constexpr VkDeviceSize kWeightBytes =
    (2ULL * dsp::kCombWaveforms + 1ULL) * dsp::kCombGridLines * kComplexBytes;

// How many observations a source that can wait lets the worker fall behind.
constexpr std::uint64_t kWaitBehind = 4;

void compute_barrier(VkCommandBuffer commands) {
    record_barrier(commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
}

}  // namespace

struct CombStage::Frame {
    struct Slot {
        gpu::Buffer tones_staging;
        gpu::Buffer tones;
        gpu::Buffer weights_staging;
        gpu::Buffer weights;
        gpu::Buffer channels;
        gpu::Buffer channels_readback;
        gpu::Buffer shared;
        gpu::Buffer powers;
        std::vector<VkDescriptorSet> channels_set;  // by hop
        std::vector<VkDescriptorSet> resynth_set;   // by hop
        VkDescriptorSet waveforms_set = VK_NULL_HANDLE;
        VkDescriptorSet predict_set = VK_NULL_HANDLE;
        // What the device is measuring for this slot, once recorded.
        std::optional<dsp::CombGridPlan> measuring;
    };
    std::array<Slot, dsp::kCombGrids> slots;
};

CombStage::CombStage(const gpu::Context& context, const CombStageConfig& config)
    : context_(&context), config_(config), canceller_(config.rate) {}

CombStage::~CombStage() {
    if (worker_.joinable()) {
        stop_.store(true, std::memory_order_release);
        posted_.fetch_add(1, std::memory_order_release);
        posted_.notify_all();
        worker_.join();
    }
    if (descriptors_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(context_->device(), descriptors_, nullptr);
    }
}

std::uint64_t CombStage::most_lag(dsp::SampleRate rate) {
    const auto hops = dsp::comb_hops(rate);
    return hops.empty() ? 0
                        : static_cast<std::uint64_t>(dsp::kCombGrids) *
                              (dsp::kCombFrameSpan + 1ULL) * hops.back();
}

Expected<std::unique_ptr<CombStage>> CombStage::create(const gpu::Context& context,
                                                       const CombStageConfig& config) {
    std::unique_ptr<CombStage> stage(new CombStage(context, config));
    stage->hops_ = dsp::comb_hops(config.rate);
    if (stage->hops_.empty()) {
        return std::unique_ptr<CombStage>{};
    }
    if (auto ready = stage->prepare(); !ready) {
        return std::unexpected(with_context(ready.error(), "comb stage"));
    }
    CombStage* self = stage.get();
    stage->worker_ = std::thread([self] { self->run_worker(); });
    return stage;
}

Status CombStage::prepare() {
    const std::uint32_t most =
        dsp::CombCanceller::most_frames(config_.rate, config_.block_samples);
    canceller_.set_most_frames(most);
    // The frames one block writes, and those before it a sample still needs.
    frame_mask_ = std::bit_ceil(most + 2 * dsp::kCombFrameSpan) - 1U;

    struct Wanted {
        gpu::ComputePipeline* pipeline;
        std::span<const std::uint32_t> spirv;
        std::uint32_t buffers;
    };
    const std::array<Wanted, 4> wanted{{
        {&channels_, gpu::shaders::comb_channels(), 5},
        {&waveforms_, gpu::shaders::comb_waveforms(), 3},
        {&predict_, gpu::shaders::comb_predict(), 5},
        {&resynth_, gpu::shaders::comb_resynth(), 6},
    }};
    for (const Wanted& w : wanted) {
        gpu::ComputePipeline::Options options;
        options.spirv = w.spirv;
        options.storage_buffer_count = w.buffers;
        options.local_size_x = config_.local_size_x;
        options.push_constant_bytes = sizeof(dsp::CombGridParams);
        auto made = gpu::ComputePipeline::create(*context_, options);
        if (!made) {
            return std::unexpected(made.error());
        }
        *w.pipeline = std::move(*made);
    }

    for (std::uint32_t slot = 0; slot < dsp::kCombGrids; ++slot) {
        auto made = gpu::Buffer::create(
            *context_, dsp::kCombGridLines * (frame_mask_ + 1ULL) * kComplexBytes, kDevice,
            gpu::MemoryKind::DeviceLocal);
        if (!made) {
            return std::unexpected(made.error());
        }
        predicted_.push_back(std::move(*made));
    }
    if (auto taps = prepare_taps(); !taps) {
        return taps;
    }
    return prepare_frames();
}

Status CombStage::prepare_taps() {
    auto runner = gpu::CommandRunner::create(*context_);
    if (!runner) {
        return std::unexpected(runner.error());
    }
    std::vector<gpu::Buffer> staging;
    std::vector<gpu::CommandRunner::BufferCopy> copies;
    const auto put = [&](const std::vector<float>& taps,
                         std::vector<gpu::Buffer>& to) -> Status {
        const VkDeviceSize bytes = taps.size() * sizeof(float);
        auto staged =
            gpu::Buffer::create(*context_, bytes, kUpload, gpu::MemoryKind::Upload);
        if (!staged) {
            return std::unexpected(staged.error());
        }
        if (auto wrote = staged->write(std::as_bytes(std::span(taps))); !wrote) {
            return wrote;
        }
        auto held =
            gpu::Buffer::create(*context_, bytes, kDevice, gpu::MemoryKind::DeviceLocal);
        if (!held) {
            return std::unexpected(held.error());
        }
        copies.push_back({staged->handle(), held->handle(), bytes});
        staging.push_back(std::move(*staged));
        to.push_back(std::move(*held));
        return {};
    };
    for (const std::uint32_t hop : hops_) {
        const dsp::CombFilter filter = dsp::design_comb_filter(hop);
        if (auto done = put(filter.analysis, analysis_); !done) {
            return done;
        }
        if (auto done = put(filter.synthesis, synthesis_); !done) {
            return done;
        }
    }
    return runner->copy(copies);
}

Status CombStage::prepare_frames() {
    const auto hops = static_cast<std::uint32_t>(hops_.size());
    const std::uint32_t slots = config_.frames_in_flight * dsp::kCombGrids;

    VkDescriptorPoolSize size{};
    size.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    size.descriptorCount = slots * (hops * (5 + 6) + 3 + 5);
    VkDescriptorPoolCreateInfo pool{};
    pool.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pool.maxSets = slots * (2 * hops + 2);
    pool.poolSizeCount = 1;
    pool.pPoolSizes = &size;
    const VkDevice device = context_->device();
    if (const VkResult result = vkCreateDescriptorPool(device, &pool, nullptr, &descriptors_);
        result != VK_SUCCESS) {
        return fail(std::format("vkCreateDescriptorPool failed ({})", gpu::result_name(result)),
                    result);
    }

    const auto make_set = [&](const gpu::ComputePipeline& pipeline,
                              std::span<const VkBuffer> buffers) -> Expected<VkDescriptorSet> {
        const VkDescriptorSetLayout layout = pipeline.descriptor_layout();
        VkDescriptorSetAllocateInfo alloc{};
        alloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        alloc.descriptorPool = descriptors_;
        alloc.descriptorSetCount = 1;
        alloc.pSetLayouts = &layout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (const VkResult result = vkAllocateDescriptorSets(device, &alloc, &set);
            result != VK_SUCCESS) {
            return fail(
                std::format("vkAllocateDescriptorSets failed ({})", gpu::result_name(result)),
                result);
        }
        if (auto wrote = write_storage_set(device, set, buffers); !wrote) {
            return std::unexpected(wrote.error());
        }
        return set;
    };

    const std::uint64_t frames = canceller_.most_frames(config_.rate, config_.block_samples);
    const VkDeviceSize channel_bytes = dsp::kCombGridLines * frames * kComplexBytes;
    const VkDeviceSize shared_bytes = dsp::kCombWaveforms * frames * kComplexBytes;
    const VkDeviceSize power_bytes = dsp::kCombGridLines * kComplexBytes;

    frames_.resize(config_.frames_in_flight);
    for (Frame& frame : frames_) {
        for (std::uint32_t s = 0; s < dsp::kCombGrids; ++s) {
            Frame::Slot& slot = frame.slots[s];
            struct Wanted {
                gpu::Buffer* buffer;
                VkDeviceSize bytes;
                VkBufferUsageFlags usage;
                gpu::MemoryKind kind;
            };
            const std::array<Wanted, 8> wanted{{
                {&slot.tones_staging, kToneBytes, kUpload, gpu::MemoryKind::Upload},
                {&slot.tones, kToneBytes, kDevice, gpu::MemoryKind::DeviceLocal},
                {&slot.weights_staging, kWeightBytes, kUpload, gpu::MemoryKind::Upload},
                {&slot.weights, kWeightBytes, kDevice, gpu::MemoryKind::DeviceLocal},
                {&slot.channels, channel_bytes, kDevice, gpu::MemoryKind::DeviceLocal},
                {&slot.channels_readback, channel_bytes, kReadback, gpu::MemoryKind::Readback},
                {&slot.shared, shared_bytes, kDevice, gpu::MemoryKind::DeviceLocal},
                {&slot.powers, power_bytes, kReadback, gpu::MemoryKind::Readback},
            }};
            for (const Wanted& w : wanted) {
                auto made = gpu::Buffer::create(*context_, w.bytes, w.usage, w.kind);
                if (!made) {
                    return std::unexpected(made.error());
                }
                *w.buffer = std::move(*made);
            }

            for (std::size_t h = 0; h < hops_.size(); ++h) {
                const VkBuffer analyse[] = {config_.ring, slot.tones.handle(), config_.table,
                                            analysis_[h].handle(), slot.channels.handle()};
                auto channels_set = make_set(channels_, analyse);
                if (!channels_set) {
                    return std::unexpected(channels_set.error());
                }
                slot.channels_set.push_back(*channels_set);
                // The ring twice, as the source and the destination.
                const VkBuffer rebuild[] = {config_.ring,           slot.tones.handle(),
                                            config_.table,          synthesis_[h].handle(),
                                            predicted_[s].handle(), config_.ring};
                auto resynth_set = make_set(resynth_, rebuild);
                if (!resynth_set) {
                    return std::unexpected(resynth_set.error());
                }
                slot.resynth_set.push_back(*resynth_set);
            }
            const VkBuffer gather[] = {slot.channels.handle(), slot.weights.handle(),
                                       slot.shared.handle()};
            auto waveforms_set = make_set(waveforms_, gather);
            if (!waveforms_set) {
                return std::unexpected(waveforms_set.error());
            }
            slot.waveforms_set = *waveforms_set;
            const VkBuffer spread[] = {slot.channels.handle(), slot.weights.handle(),
                                       slot.shared.handle(), predicted_[s].handle(),
                                       slot.powers.handle()};
            auto predict_set = make_set(predict_, spread);
            if (!predict_set) {
                return std::unexpected(predict_set.error());
            }
            slot.predict_set = *predict_set;
        }
    }
    return {};
}

void CombStage::run_worker() {
    while (!stop_.load(std::memory_order_acquire)) {
        const std::uint64_t seen = posted_.load(std::memory_order_acquire);
        (void)canceller_.work();
        worked_.store(seen, std::memory_order_release);
        worked_.notify_all();
        posted_.wait(seen, std::memory_order_acquire);
    }
}

void CombStage::read_back(std::uint32_t frame) {
    bool any = false;
    for (Frame::Slot& slot : frames_[frame].slots) {
        if (!slot.measuring.has_value()) {
            continue;
        }
        dsp::CombGridObservation seen;
        seen.plan = std::move(*slot.measuring);
        slot.measuring.reset();
        const std::size_t lines = seen.plan.tones.size();
        seen.channels.resize(lines * seen.plan.frames);
        if (!slot.channels_readback.read(std::as_writable_bytes(std::span(seen.channels)))) {
            // The worker sees a hole, as it does after lost samples.
            continue;
        }
        if (seen.plan.weights != nullptr) {
            seen.powers.resize(lines);
            if (!slot.powers.read(std::as_writable_bytes(std::span(seen.powers)))) {
                continue;
            }
        }
        canceller_.observe(std::move(seen));
        any = true;
    }
    if (!any) {
        return;
    }
    ++handed_;
    posted_.store(handed_, std::memory_order_release);
    posted_.notify_all();
    if (config_.may_wait) {
        for (std::uint64_t done = worked_.load(std::memory_order_acquire);
             done + kWaitBehind < handed_; done = worked_.load(std::memory_order_acquire)) {
            worked_.wait(done, std::memory_order_acquire);
        }
    }
}

dsp::CombGridParams CombStage::params_of(const dsp::CombGridPlan& grid) const {
    dsp::CombGridParams params;
    params.ring_mask = config_.ring_mask;
    params.first = static_cast<std::uint32_t>((grid.first_frame * grid.hop) & config_.ring_mask);
    params.frames = grid.frames;
    params.lines = static_cast<std::uint32_t>(grid.tones.size());
    params.hop_log2 = static_cast<std::uint32_t>(std::countr_zero(grid.hop));
    params.waveforms = grid.weights != nullptr ? grid.weights->waveforms : 0U;
    params.frame_first = static_cast<std::uint32_t>(grid.first_frame & frame_mask_);
    params.frame_mask = frame_mask_;
    params.history = grid.history;
    return params;
}

Expected<dsp::CombStagePlan> CombStage::plan(std::uint32_t frame, dsp::SampleIndex from,
                                             dsp::SampleIndex end) {
    dsp::CombStagePlan plan = canceller_.plan(from, end);
    for (const dsp::CombGridPlan& grid : plan.grids) {
        Frame::Slot& slot = frames_[frame].slots[grid.slot];
        if (auto valid = dsp::validate(params_of(grid)); !valid) {
            return std::unexpected(with_context(valid.error(), "comb stage"));
        }
        if (auto wrote = slot.tones_staging.write(std::as_bytes(std::span(grid.tones))); !wrote) {
            return std::unexpected(with_context(wrote.error(), "comb stage tones"));
        }
        if (grid.weights != nullptr) {
            if (auto wrote =
                    slot.weights_staging.write(std::as_bytes(std::span(grid.weights->values)));
                !wrote) {
                return std::unexpected(with_context(wrote.error(), "comb stage weights"));
            }
        }
    }
    return plan;
}

std::uint32_t CombStage::record(std::uint32_t frame, VkCommandBuffer commands,
                                const dsp::CombStagePlan& plan) {
    if (plan.grids.empty()) {
        return 0;
    }
    for (const dsp::CombGridPlan& grid : plan.grids) {
        Frame::Slot& slot = frames_[frame].slots[grid.slot];
        VkBufferCopy region{};
        region.size = grid.tones.size() * sizeof(dsp::CombTone);
        vkCmdCopyBuffer(commands, slot.tones_staging.handle(), slot.tones.handle(), 1, &region);
        if (grid.weights != nullptr) {
            region.size = grid.weights->values.size() * kComplexBytes;
            vkCmdCopyBuffer(commands, slot.weights_staging.handle(), slot.weights.handle(), 1,
                            &region);
        }
    }

    // The block's own writes to the ring, the copies above, and the blocks
    // before this one, whose predictions and cleaned samples are read here.
    record_barrier(commands,
                   VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

    std::uint32_t dispatches = 0;
    const std::uint32_t local = config_.local_size_x;
    for (const dsp::CombGridPlan& grid : plan.grids) {
        Frame::Slot& slot = frames_[frame].slots[grid.slot];
        const auto hop = static_cast<std::size_t>(std::ranges::find(hops_, grid.hop) -
                                                  hops_.begin());
        const dsp::CombGridParams params = params_of(grid);
        const auto pushed = std::as_bytes(std::span<const dsp::CombGridParams>(&params, 1));
        const std::uint64_t values = static_cast<std::uint64_t>(params.lines) * params.frames;

        record_dispatch(commands, channels_, slot.channels_set[hop], pushed,
                        group_count(values, local));
        ++dispatches;
        record_barrier(commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
        VkBufferCopy region{};
        region.size = values * kComplexBytes;
        vkCmdCopyBuffer(commands, slot.channels.handle(), slot.channels_readback.handle(), 1,
                        &region);

        if (grid.weights != nullptr) {
            record_dispatch(
                commands, waveforms_, slot.waveforms_set, pushed,
                group_count(static_cast<std::uint64_t>(params.waveforms) * params.frames, local));
            compute_barrier(commands);
            record_dispatch(commands, predict_, slot.predict_set, pushed,
                            group_count(params.lines, local));
            // The resynthesis overwrites what the channels pass read.
            record_barrier(commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
            record_dispatch(
                commands, resynth_, slot.resynth_set[hop], pushed,
                group_count(static_cast<std::uint64_t>(params.frames) << params.hop_log2, local));
            compute_barrier(commands);
            dispatches += 3;
        }
        slot.measuring = grid;
    }
    record_barrier(commands,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                   VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
    return dispatches;
}

}  // namespace revenant::engine
