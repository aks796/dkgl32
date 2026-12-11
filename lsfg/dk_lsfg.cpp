// Copyright 2026 aks796
// SPDX-License-Identifier: GPL-3.0-or-later
//
// dkgl32 frame generation with lsfg-deko3d: Lossless Scaling's passes as deko3d compute dispatches
// on dkgl's device (dk_lsfg.h). This is Spectra's (Dekopon-32) dk_lsfg_native.cpp (round as) with
// dkgl32's changes: a prepare-only open, open progress, the open's 0/1/-1 result, uam through
// dkgl32's bridge (lsfg-deko3d/shim/UamBridge.h) on the open's own thread, a 128 MB chain budget
// (Cemu-nx's, for dkgl's 720p windows), no synchronous open.
//
// The library (lsfg-deko3d/) and the way this file drives it come from NaGaa95/Cemu-nx:
// third_party/lsfg-deko3d and src/Cafe/HW/Latte/Renderer/Deko3D/DKFrameGenerator.cpp +
// DKFrameGenerationShaders.cpp (Copyright 2026 Dolphin Emulator Project, Copyright 2026
// PalindromicBreadLoaf <palindromicbreadloaf@tuta.com>, GPL-2.0-or-later / GPL-3.0-or-later).
// Spectra's differences: the passes run on a queue of their own (the caller's fences order it),
// the caller copies its frame straight into the history image lsfg reads, the shaders are prepared
// on a thread of their own while the game runs, and an open can be cancelled. Nothing here may
// throw past the C API.

#include "dk_lsfg.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <numeric>
#include <string>
#include <string_view>
#include <vector>

#include <pthread.h>
#include <sys/stat.h>

#include <deko3d.h>

#include <lsfg/backend/binding.hpp>
#include <lsfg/backend/cache_load.hpp>
#include <lsfg/backend/layout.hpp>
#include <lsfg/backend/schedule.hpp>
#include <lsfg/common/cache_format.hpp>
#include <lsfg/common/cache_store.hpp>
#include <lsfg/common/dksh.hpp>
#include <lsfg/common/error.hpp>
#include <lsfg/common/image_graph.hpp>
#include <lsfg/common/prepare.hpp>

namespace {

namespace backend = lsfg::backend;
namespace graph = lsfg::graph;

constexpr uint32_t kDescriptorSize = sizeof(DkImageDescriptor);
static_assert(sizeof(DkImageDescriptor) == sizeof(DkSamplerDescriptor));
static_assert(backend::uniform_buffer_stride % DK_UNIFORM_BUF_ALIGNMENT == 0);
static_assert(backend::max_texture_slots <= DK_NUM_TEXTURE_BINDINGS);
static_assert(backend::max_storage_slots <= DK_NUM_IMAGE_BINDINGS);
static_assert(graph::history_image_count == 2, "dk_lsfg.h names two source images");

/// What one frame's chain may take (Cemu-nx's 128 MB: dkgl windows are 1280x720, Spectra's
/// compose size was about 853x480 with 96 MB).
constexpr uint64_t kMemoryBudget = 128ull * 1024 * 1024;
/// Command memory for one frame's dispatches; two frames in flight.
constexpr uint32_t kCmdSlotSize = 128 * 1024;
constexpr uint32_t kCmdSlots = 2;
/// The open's own thread runs SPIRV-Cross (which recurses on big shaders: 2 MiB was enough in
/// Spectra) and then uam on each shader (dkgl's compile thread runs uam in 2 MiB): one after the
/// other, so 4 MiB leaves room for both; 2 MiB when a 4 MiB stack cannot be had.
constexpr size_t kOpenStack = 4u << 20;
constexpr size_t kOpenStackFallback = 2u << 20;

void (*g_log)(const char*) = nullptr;

void Logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void Logf(const char* fmt, ...) {
    if (!g_log) {
        return;
    }
    char line[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    g_log(line);
}

void SetError(char* error, size_t size, const std::string& text) {
    if (error && size) {
        std::snprintf(error, size, "%s", text.c_str());
    }
}

std::string ErrorText(const char* what, lsfg::ErrorCode code) {
    return std::string(what) + " (" + std::string(lsfg::error_name(code)) + ")";
}

uint64_t AlignUp(uint64_t value, uint64_t align) {
    return (value + align - 1) & ~(align - 1);
}

uint64_t MillisSince(std::chrono::steady_clock::time_point start) {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - start)
                                     .count());
}

/// mkdir -p.
bool MakeDirectories(const std::string& path) {
    for (size_t i = 1; i <= path.size(); ++i) {
        if (i == path.size() || path[i] == '/') {
            const std::string part = path.substr(0, i);
            if (part.empty() || part.back() == ':') {
                continue; // "sdmc:"
            }
            if (mkdir(part.c_str(), 0777) != 0 && errno != EEXIST) {
                return false;
            }
        }
    }
    return true;
}

bool ReadFile(const char* path, std::vector<uint8_t>& out) {
    FILE* file = std::fopen(path, "rb");
    if (!file) {
        return false;
    }
    bool ok = std::fseek(file, 0, SEEK_END) == 0;
    const long size = ok ? std::ftell(file) : -1;
    ok = ok && size > 0 && size <= 512l * 1024 * 1024 && std::fseek(file, 0, SEEK_SET) == 0;
    if (ok) {
        out.resize(static_cast<size_t>(size));
        ok = std::fread(out.data(), 1, out.size(), file) == out.size();
    }
    std::fclose(file);
    return ok;
}

/// Thrown from prepare::run's progress callback to leave it once an open is cancelled.
struct Cancelled {};

DkMemBlock CreateBlock(DkDevice device, uint64_t size, uint32_t flags) {
    const uint64_t rounded = AlignUp(size, DK_MEMBLOCK_ALIGNMENT);
    if (rounded == 0 || rounded > backend::max_memory_block_bytes) {
        return nullptr;
    }
    DkMemBlockMaker maker;
    dkMemBlockMakerDefaults(&maker, device, static_cast<uint32_t>(rounded));
    maker.flags = flags;
    return dkMemBlockCreate(&maker);
}

void DestroyBlock(DkMemBlock& block) {
    if (block) {
        dkMemBlockDestroy(block);
        block = nullptr;
    }
}

void DescribeSampler(uint32_t index, DkSampler* sampler) {
    dkSamplerDefaults(sampler);
    sampler->minFilter = DkFilter_Linear;
    sampler->magFilter = DkFilter_Linear;
    sampler->mipFilter = DkMipFilter_Linear;
    const bool clamp_to_edge = index == static_cast<uint32_t>(graph::Sampler::edge) ||
                               index == backend::introduced_sampler;
    for (DkWrapMode& mode : sampler->wrapMode) {
        mode = clamp_to_edge ? DkWrapMode_ClampToEdge : DkWrapMode_ClampToBorder;
    }
    if (index == static_cast<uint32_t>(graph::Sampler::border_white)) {
        for (auto& channel : sampler->borderColor) {
            channel.value_f = 1.0f;
        }
    }
}

DkImageFormat ImageFormat(graph::Format format) {
    switch (format) {
    case graph::Format::rgba8:
        return DkImageFormat_RGBA8_Unorm;
    case graph::Format::r8:
        return DkImageFormat_R8_Unorm;
    case graph::Format::rgba16f:
        return DkImageFormat_RGBA16_Float;
    }
    return DkImageFormat_None;
}

} // namespace

struct DkLsfg {
    DkDevice device{};
    graph::Config config{};
    lsfg::cache::Loaded cache;
    backend::Schedule schedule;
    backend::Plan plan;
    backend::DescriptorLayout descriptors;

    DkMemBlock code_memory{};
    DkMemBlock image_memory{}; ///< the chain's own images
    DkMemBlock frame_memory{}; ///< the history (source) and generated images
    DkMemBlock descriptor_memory{};
    DkMemBlock uniform_memory{};
    DkMemBlock cmd_memory{};
    DkMemBlock report_memory{}; ///< round aw: GPU timestamps, start/end per command slot
    DkLsfgStats stats{};
    std::vector<DkShader> shaders;
    std::vector<DkImage> images; ///< indexed like plan.images; history/generated ones unused
    std::vector<bool> owned;
    std::array<DkImage, graph::history_image_count> history{};
    std::vector<DkImage> generated;

    DkQueue queue{};
    DkCmdBuf cmdbuf{};
    struct Slot {
        DkFence fence{};
        bool pending{};
    };
    std::array<Slot, kCmdSlots> slots{};
    uint32_t slot_cursor{};

    std::vector<uint8_t> hazards;
    std::vector<uint32_t> hazard_images;
    uint32_t frame{};
    uint32_t frames_since_reset{};

    static constexpr uint8_t kHazardRead = 1 << 0;
    static constexpr uint8_t kHazardWritten = 1 << 1;

    ~DkLsfg() {
        if (queue) {
            dkQueueWaitIdle(queue);
            dkQueueDestroy(queue);
        }
        if (cmdbuf) {
            dkCmdBufDestroy(cmdbuf);
        }
        DestroyBlock(cmd_memory);
        DestroyBlock(report_memory);
        DestroyBlock(uniform_memory);
        DestroyBlock(descriptor_memory);
        DestroyBlock(frame_memory);
        DestroyBlock(image_memory);
        DestroyBlock(code_memory);
    }

    const DkImage* ChainImage(uint32_t index) const {
        if (owned[index]) {
            return &images[index];
        }
        if (index < graph::history_image_count) {
            return &history[index];
        }
        const uint32_t output = index - graph::history_image_count;
        return output < generated.size() ? &generated[output] : nullptr;
    }

    void MarkImage(uint32_t image, uint8_t hazard) {
        if (hazards[image] == 0) {
            hazard_images.push_back(image);
        }
        hazards[image] |= hazard;
    }

    void ClearHazards() {
        for (const uint32_t image : hazard_images) {
            hazards[image] = 0;
        }
        hazard_images.clear();
    }
};

namespace {

/// The cache folder for one shader set: <root>deko3d/{performance,quality}.
std::string CacheDirectory(const char* root, bool performance) {
    std::string dir = root ? root : "";
    if (!dir.empty() && dir.back() != '/') {
        dir += '/';
    }
    return dir + "deko3d/" + (performance ? "performance" : "quality");
}

/// The shaders for `performance` from the cache, prepared from the DLL first when they are not
/// there (or do not fit this build: another uam or SPIRV-Cross). `cancel` stops a preparation.
bool LoadShaders(const DkLsfgInfo* info, const std::atomic<bool>* cancel,
                 std::atomic<uint32_t>* counter, lsfg::cache::Loaded& out, std::string& error) {
    const bool performance = info->performance_mode != 0;
    const std::string directory = CacheDirectory(info->shader_cache, performance);
    if (lsfg::succeeded(lsfg::cache::read(directory, out))) {
        return true;
    }

    const auto start = std::chrono::steady_clock::now();
    std::vector<uint8_t> image;
    if (!ReadFile(info->dll_path, image)) {
        error = std::string("Lossless.dll could not be read: ") + (info->dll_path ? info->dll_path : "");
        return false;
    }
    const lsfg::prepare::Options options{
        .precision = lsfg::shaders::Precision::high,
        .graph = {.performance = performance},
    };
    lsfg::prepare::Result result;
    size_t done = 0;
    const lsfg::prepare::Progress progress = [&](const lsfg::prepare::ModuleReport&) {
        ++done;
        if (counter) {
            counter->store(static_cast<uint32_t>(done), std::memory_order_relaxed);
        }
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            throw Cancelled{};
        }
    };
    Logf("lsfg-deko3d: preparing the %s shaders from Lossless.dll (the first time only)",
         performance ? "performance" : "quality");
    const lsfg::ErrorCode prepared = lsfg::prepare::run(image, options, result, progress);
    image.clear();
    image.shrink_to_fit();
    if (!lsfg::succeeded(prepared)) {
        error = ErrorText("the shaders could not be prepared", prepared);
        return false;
    }
    if (!MakeDirectories(directory)) {
        error = "the shader cache folder could not be made: " + directory;
        return false;
    }
    const lsfg::ErrorCode written = lsfg::cache::write(directory, result.contents);
    if (!lsfg::succeeded(written) || !lsfg::succeeded(lsfg::cache::read(directory, out)) ||
        !lsfg::cache::same_modules(out, result.contents)) {
        error = "the shader cache could not be saved and read back: " + directory;
        return false;
    }
    Logf("lsfg-deko3d: %zu shaders prepared in %llu ms (cached in %s)", done,
         static_cast<unsigned long long>(MillisSince(start)), directory.c_str());
    return true;
}

bool LoadChain(DkLsfg& lsfg, std::string& error) {
    if (const lsfg::ErrorCode code = graph::build(lsfg.config, lsfg.cache.graph);
        !lsfg::succeeded(code)) {
        error = ErrorText("this configuration has no chain", code);
        return false;
    }
    lsfg::cache::describe(lsfg.cache.header, lsfg.cache.graph);

    std::vector<lsfg::cache::PassEntry> passes;
    std::vector<lsfg::cache::SlotEntry> slots;
    for (const lsfg::cache::LoadedPass& pass : lsfg.cache.passes) {
        lsfg::cache::PassEntry entry = pass.entry;
        entry.slot_first = static_cast<uint32_t>(slots.size());
        passes.push_back(entry);
        slots.insert(slots.end(), pass.slots.begin(), pass.slots.end());
    }
    if (const lsfg::ErrorCode code =
            lsfg::cache::validate(lsfg.cache.header, passes, slots, lsfg.cache.graph);
        !lsfg::succeeded(code)) {
        error = ErrorText("the prepared shaders do not fit this configuration", code);
        return false;
    }
    if (const lsfg::ErrorCode code = backend::schedule(lsfg.cache.graph, lsfg.schedule);
        !lsfg::succeeded(code)) {
        error = ErrorText("the chain cannot be scheduled", code);
        return false;
    }
    return true;
}

bool LoadModules(DkLsfg& lsfg, std::string& error) {
    std::vector<uint32_t> offsets;
    offsets.reserve(lsfg.cache.passes.size());
    backend::Arena arena;
    for (const lsfg::cache::LoadedPass& pass : lsfg.cache.passes) {
        lsfg::dksh::FileHeader header;
        std::memcpy(&header, pass.dksh.data(), sizeof(header));
        offsets.push_back(arena.place(header.code_size, DK_SHADER_CODE_ALIGNMENT));
    }
    static_cast<void>(arena.place(DK_SHADER_CODE_UNUSABLE_SIZE, 1));
    if (arena.overflowed()) {
        error = "its shaders do not fit in one code block";
        return false;
    }
    lsfg.code_memory =
        CreateBlock(lsfg.device, arena.block_size(),
                    DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code);
    if (!lsfg.code_memory) {
        error = "there is not enough memory for its shaders";
        return false;
    }
    auto* code = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(lsfg.code_memory));
    lsfg.shaders.assign(lsfg.cache.passes.size(), DkShader{});
    for (size_t i = 0; i < lsfg.cache.passes.size(); ++i) {
        const lsfg::cache::LoadedPass& pass = lsfg.cache.passes[i];
        lsfg::dksh::FileHeader header;
        std::memcpy(&header, pass.dksh.data(), sizeof(header));
        std::memcpy(code + offsets[i], pass.dksh.data() + header.control_size, header.code_size);
        DkShaderMaker maker;
        dkShaderMakerDefaults(&maker, lsfg.code_memory, offsets[i]);
        maker.control = pass.dksh.data();
        dkShaderInitialize(&lsfg.shaders[i], &maker);
        if (!dkShaderIsValid(&lsfg.shaders[i])) {
            error = "one of its shaders would not load";
            return false;
        }
    }
    return true;
}

/// The history (source) and generated images in one block: the renderer copies its frame into a
/// history image and copies or blits the generated ones out (2D engine); the chain samples the
/// history and writes the generated ones (load/store).
bool AllocateFrames(DkLsfg& lsfg, uint32_t width, uint32_t height, uint32_t generated,
                    std::string& error) {
    const uint32_t count = graph::history_image_count + generated;
    std::vector<DkImageLayout> layouts(count);
    std::vector<uint32_t> offsets(count);
    backend::Arena arena;
    for (uint32_t i = 0; i < count; ++i) {
        DkImageLayoutMaker maker;
        dkImageLayoutMakerDefaults(&maker, lsfg.device);
        maker.flags = DkImageFlags_Usage2DEngine |
                      (i >= graph::history_image_count ? DkImageFlags_UsageLoadStore : 0);
        maker.format = DkImageFormat_RGBA8_Unorm;
        maker.dimensions[0] = width;
        maker.dimensions[1] = height;
        dkImageLayoutInitialize(&layouts[i], &maker);
        offsets[i] = arena.place(dkImageLayoutGetSize(&layouts[i]),
                                 dkImageLayoutGetAlignment(&layouts[i]));
    }
    if (arena.overflowed()) {
        error = "its frames do not fit in one memory block";
        return false;
    }
    lsfg.frame_memory = CreateBlock(lsfg.device, arena.block_size(),
                                    DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image);
    if (!lsfg.frame_memory) {
        error = "there is not enough memory for its frames";
        return false;
    }
    for (uint32_t i = 0; i < graph::history_image_count; ++i) {
        dkImageInitialize(&lsfg.history[i], &layouts[i], lsfg.frame_memory, offsets[i]);
    }
    lsfg.generated.assign(generated, DkImage{});
    for (uint32_t i = 0; i < generated; ++i) {
        const uint32_t k = graph::history_image_count + i;
        dkImageInitialize(&lsfg.generated[i], &layouts[k], lsfg.frame_memory, offsets[k]);
    }
    return true;
}

bool AllocateImages(DkLsfg& lsfg, std::string& error) {
    const size_t count = lsfg.plan.images.size();
    std::vector<DkImageLayout> layouts(count);
    std::vector<uint32_t> offsets(count, 0);
    lsfg.images.assign(count, DkImage{});
    lsfg.owned.assign(count, false);

    backend::Arena arena;
    for (uint32_t i = 0; i < count; ++i) {
        const backend::ImagePlan& image = lsfg.plan.images[i];
        if (image.role == graph::ImageRole::history || image.role == graph::ImageRole::generated) {
            continue; // AllocateFrames
        }
        // deko3d lays out 6..8 rows with one-gob tiles but describes the image with two, which would
        // reach into the next image of the block: ask for the tile of the layout (Cemu-nx).
        DkImageLayoutMaker maker;
        dkImageLayoutMakerDefaults(&maker, lsfg.device);
        maker.flags = DkImageFlags_UsageLoadStore |
                      (image.extent.height <= 8 ? DkImageFlags_CustomTileSize : 0);
        maker.tileSize = DkTileSize_OneGob;
        maker.format = ImageFormat(image.format);
        maker.dimensions[0] = image.extent.width;
        maker.dimensions[1] = image.extent.height;
        dkImageLayoutInitialize(&layouts[i], &maker);
        offsets[i] = arena.place(dkImageLayoutGetSize(&layouts[i]),
                                 dkImageLayoutGetAlignment(&layouts[i]));
        lsfg.owned[i] = true;
    }
    if (arena.overflowed()) {
        error = "its images do not fit in one memory block";
        return false;
    }
    lsfg.image_memory = CreateBlock(
        lsfg.device, arena.block_size(),
        DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image | DkMemBlockFlags_ZeroFillInit);
    if (!lsfg.image_memory) {
        error = "there is not enough memory for its images";
        return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (lsfg.owned[i]) {
            dkImageInitialize(&lsfg.images[i], &layouts[i], lsfg.image_memory, offsets[i]);
        }
    }
    return true;
}

void WriteDescriptors(DkLsfg& lsfg) {
    auto* table = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(lsfg.descriptor_memory));
    for (uint32_t i = 0; i < lsfg.descriptors.images.size(); ++i) {
        const backend::ImageDescriptors& entry = lsfg.descriptors.images[i];
        const DkImage* image = lsfg.ChainImage(i);
        if (!image) {
            continue;
        }
        DkImageView view;
        dkImageViewDefaults(&view, image);
        if (entry.sampled != backend::no_descriptor) {
            dkImageDescriptorInitialize(
                reinterpret_cast<DkImageDescriptor*>(table + entry.sampled * kDescriptorSize), &view,
                false, false);
        }
        if (entry.storage != backend::no_descriptor) {
            dkImageDescriptorInitialize(
                reinterpret_cast<DkImageDescriptor*>(table + entry.storage * kDescriptorSize), &view,
                true, false);
        }
    }
    uint8_t* samplers = table + lsfg.descriptors.image_descriptors * kDescriptorSize;
    for (uint32_t i = 0; i < backend::sampler_descriptor_count; ++i) {
        DkSampler sampler;
        DescribeSampler(i, &sampler);
        dkSamplerDescriptorInitialize(
            reinterpret_cast<DkSamplerDescriptor*>(samplers + i * kDescriptorSize), &sampler);
    }
}

void WriteUniformBuffers(DkLsfg& lsfg) {
    if (!lsfg.uniform_memory) {
        return;
    }
    auto* buffers = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(lsfg.uniform_memory));
    for (uint32_t i = 0; i < lsfg.plan.uniform_buffers; ++i) {
        const graph::ConstantBuffer contents = graph::constant_buffer(i, lsfg.config);
        std::memcpy(buffers + i * backend::uniform_buffer_stride, &contents, sizeof(contents));
    }
}

/// The chain for this frame size (graph, schedule and plan). The flow scale is raised by the least
/// that works when the chain's smallest images would round to nothing: its pyramid halves the flow
/// image several times, and at the renderer's 853x480 a 25% flow (213x120) runs out of rows (Cemu-nx's
/// Wii U frames are 720p).
bool PlanChain(DkLsfg& lsfg, uint32_t width, uint32_t height, uint32_t percent, std::string& error) {
    static constexpr std::string_view kEmpty = "an output extent the chain rounds away to nothing";
    for (uint32_t p = percent; p <= 100; ++p) {
        const uint32_t divisor = std::gcd(p, 100u);
        lsfg.config.flow_numerator = p / divisor;
        lsfg.config.flow_denominator = 100u / divisor;
        if (!LoadChain(lsfg, error)) {
            return false;
        }
        const backend::Request request{
            .config = lsfg.config,
            .precision = lsfg::cache::Precision::high,
            .output = {width, height},
            .memory_budget_bytes = kMemoryBudget,
        };
        backend::Rejection why;
        if (backend::accept(lsfg.cache, request, lsfg.plan, why)) {
            if (p != percent) {
                Logf("lsfg-deko3d: flow scale %u%% instead of %u%% (at %ux%u the chain's smallest "
                     "images would be empty)",
                     p, percent, width, height);
            }
            return true;
        }
        if (why.code == lsfg::ErrorCode::out_of_memory) {
            error = "a " + std::to_string(width) + "x" + std::to_string(height) +
                    " frame needs more memory than it is allowed (lower the flow scale)";
            return false;
        }
        if (why.reason != kEmpty) {
            error = "the chain cannot run at " + std::to_string(width) + "x" +
                    std::to_string(height) + " (" + std::string(why.reason) + ")";
            return false;
        }
    }
    error = "the chain cannot run at " + std::to_string(width) + "x" + std::to_string(height) +
            " (too small at any flow scale)";
    return false;
}

bool Allocate(DkLsfg& lsfg, uint32_t width, uint32_t height, std::string& error) {
    if (const lsfg::ErrorCode code = backend::describe(lsfg.cache.graph, lsfg.descriptors);
        !lsfg::succeeded(code)) {
        error = ErrorText("its descriptors cannot be laid out", code);
        return false;
    }
    for (uint32_t dispatch = 0; dispatch < lsfg.cache.graph.dispatches.size(); ++dispatch) {
        for (uint32_t phase = 0; phase < lsfg.cache.graph.dispatches[dispatch].variant_count;
             ++phase) {
            backend::DispatchBinding binding;
            if (const lsfg::ErrorCode code = backend::bind(lsfg.cache, lsfg.plan, lsfg.descriptors,
                                                           dispatch, phase, binding);
                !lsfg::succeeded(code)) {
                error = ErrorText("a dispatch cannot be bound", code);
                return false;
            }
        }
    }
    if (!AllocateFrames(lsfg, width, height, lsfg.config.generated_frames, error) ||
        !AllocateImages(lsfg, error)) {
        return false;
    }
    lsfg.descriptor_memory = CreateBlock(
        lsfg.device,
        static_cast<uint64_t>(lsfg.descriptors.image_descriptors + backend::sampler_descriptor_count) *
            kDescriptorSize,
        DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    if (lsfg.plan.uniform_buffers != 0) {
        lsfg.uniform_memory = CreateBlock(
            lsfg.device,
            static_cast<uint64_t>(lsfg.plan.uniform_buffers) * backend::uniform_buffer_stride,
            DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    }
    if (!lsfg.descriptor_memory || (lsfg.plan.uniform_buffers != 0 && !lsfg.uniform_memory)) {
        error = "there is not enough memory for its descriptors";
        return false;
    }
    WriteDescriptors(lsfg);
    WriteUniformBuffers(lsfg);
    lsfg.hazards.assign(lsfg.cache.graph.images.size(), 0);
    lsfg.hazard_images.clear();
    lsfg.hazard_images.reserve(lsfg.cache.graph.images.size());
    return true;
}

/// The chain's queue (its per-warp scratch sized for the shaders) and its command memory.
bool MakeQueue(DkLsfg& lsfg, std::string& error) {
    DkQueueMaker queue_maker;
    dkQueueMakerDefaults(&queue_maker, lsfg.device);
    queue_maker.perWarpScratchMemorySize = static_cast<uint32_t>(std::max<uint64_t>(
        queue_maker.perWarpScratchMemorySize,
        AlignUp(lsfg.plan.max_scratch_bytes_per_warp, DK_PER_WARP_SCRATCH_MEM_ALIGNMENT)));
    // Round ay (HW, SM3DL 2x: "submitting" ~2.9 s of every 10 s, ~10 ms a frame, with lsfg itself
    // 3.65 ms a frame on the GPU): at submit the queue writes every dispatch's job (QMD + driver
    // constbuf, ~1 KB) into its own command memory, ~100 KB a frame. The default 64 KB ring then
    // runs full mid-frame and the submit waits on the CPU for the GPU to get through this frame's
    // first dispatches, which start only after the game's frame (ready). 1 MiB holds several
    // frames; the flush threshold stays an eighth of it.
    queue_maker.commandMemorySize = 1u << 20;
    queue_maker.flushThreshold = queue_maker.commandMemorySize / 8;
    lsfg.queue = dkQueueCreate(&queue_maker);
    if (!lsfg.queue) {
        error = "its queue could not be made";
        return false;
    }
    lsfg.cmd_memory = CreateBlock(lsfg.device, uint64_t{kCmdSlotSize} * kCmdSlots,
                                  DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    if (!lsfg.cmd_memory) {
        error = "there is not enough memory for its commands";
        return false;
    }
    // Round aw: where each slot's list writes its GPU timestamps (none kept if this fails).
    lsfg.report_memory = CreateBlock(lsfg.device, DK_MEMBLOCK_ALIGNMENT,
                                     DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    if (lsfg.report_memory) {
        std::memset(dkMemBlockGetCpuAddr(lsfg.report_memory), 0, DK_MEMBLOCK_ALIGNMENT);
    }
    DkCmdBufMaker cmd_maker;
    dkCmdBufMakerDefaults(&cmd_maker, lsfg.device);
    lsfg.cmdbuf = dkCmdBufCreate(&cmd_maker);
    if (!lsfg.cmdbuf) {
        error = "its command buffer could not be made";
        return false;
    }
    return true;
}

/// 1 = opened (`*out`; NULL for a prepare-only open), -1 = failed (`error`).
int OpenImpl(const DkLsfgInfo* info, const std::atomic<bool>* cancel,
             std::atomic<uint32_t>* progress, DkLsfg** out, char* error, size_t error_size) {
    *out = nullptr;
    const auto start = std::chrono::steady_clock::now();
    auto lsfg = std::make_unique<DkLsfg>();
    lsfg->device = info->device;
    const uint32_t generated =
        std::clamp<uint32_t>(info->generated_frames, 1u, graph::max_generated_frames);
    // flow_scale 0.12 .. 1.0 in percent (the settings step); PlanChain makes it a fraction.
    uint32_t percent = static_cast<uint32_t>(info->flow_scale * 100.0f + 0.5f);
    percent = std::clamp<uint32_t>(percent, 1u, 100u);
    lsfg->config = graph::Config{
        .performance = info->performance_mode != 0,
        .generated_frames = generated,
    };

    std::string why;
    try {
        if (!LoadShaders(info, cancel, progress, lsfg->cache, why)) {
            SetError(error, error_size, why);
            return -1;
        }
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            SetError(error, error_size, "cancelled");
            return -1;
        }
        if (info->prepare_only) {
            return 1; // the cache is there; the chain is opened when it is needed
        }
        if (!PlanChain(*lsfg, info->width, info->height, percent, why) || !LoadModules(*lsfg, why) ||
            !Allocate(*lsfg, info->width, info->height, why) || !MakeQueue(*lsfg, why)) {
            SetError(error, error_size, why);
            return -1;
        }
    } catch (const Cancelled&) {
        SetError(error, error_size, "cancelled");
        return -1;
    } catch (const std::exception& e) {
        SetError(error, error_size, e.what());
        return -1;
    } catch (...) {
        SetError(error, error_size, "unknown error");
        return -1;
    }
    Logf("lsfg-deko3d: chain open at %ux%u (%ux, flow %u/%u, %s): %zu dispatches, %zu images "
         "(%llu KB own), cycle %u, warm-up %u, %u B scratch per warp, in %llu ms",
         info->width, info->height, generated + 1, lsfg->config.flow_numerator,
         lsfg->config.flow_denominator, lsfg->config.performance ? "performance" : "quality",
         lsfg->cache.graph.dispatches.size(), lsfg->plan.images.size(),
         static_cast<unsigned long long>(lsfg->plan.owned_image_bytes / 1024), lsfg->schedule.cycle,
         lsfg->schedule.warmup_frames, lsfg->plan.max_scratch_bytes_per_warp,
         static_cast<unsigned long long>(MillisSince(start)));
    *out = lsfg.release();
    return 1;
}

/// Records one dispatch (Cemu-nx's DKFrameGenerator::Record): a barrier only where an image it
/// reads was written, or one it writes was touched, since the last barrier.
bool Record(DkLsfg& lsfg, uint32_t dispatch, uint32_t phase, std::string& error) {
    backend::DispatchBinding binding;
    if (const lsfg::ErrorCode code =
            backend::bind(lsfg.cache, lsfg.plan, lsfg.descriptors, dispatch, phase, binding);
        !lsfg::succeeded(code)) {
        error = ErrorText("a dispatch cannot be bound", code);
        return false;
    }
    const DkCmdBuf cmd = lsfg.cmdbuf;
    bool wait = false;
    uint32_t invalidate = 0;
    for (uint32_t i = 0; i < binding.texture_count; ++i) {
        if (lsfg.hazards[binding.textures[i].image] & DkLsfg::kHazardWritten) {
            wait = true;
            invalidate |= DkInvalidateFlags_Image;
        }
    }
    for (uint32_t i = 0; i < binding.storage_count; ++i) {
        if (lsfg.hazards[binding.storages[i].image] != 0) {
            wait = true;
        }
    }
    if (wait) {
        dkCmdBufBarrier(cmd, DkBarrier_Primitives, invalidate);
        lsfg.ClearHazards();
    }
    for (uint32_t i = 0; i < binding.texture_count; ++i) {
        lsfg.MarkImage(binding.textures[i].image, DkLsfg::kHazardRead);
    }
    for (uint32_t i = 0; i < binding.storage_count; ++i) {
        lsfg.MarkImage(binding.storages[i].image, DkLsfg::kHazardWritten);
    }

    const DkShader* shader = &lsfg.shaders[binding.pass];
    dkCmdBufBindShaders(cmd, DkStageFlag_Compute, &shader, 1);

    std::array<DkResHandle, backend::max_texture_slots> textures{};
    uint32_t texture_slots = 0;
    for (uint32_t i = 0; i < binding.texture_count; ++i) {
        const backend::TextureBinding& texture = binding.textures[i];
        textures[texture.slot] = dkMakeTextureHandle(texture.descriptor, texture.sampler);
        texture_slots = std::max(texture_slots, texture.slot + 1);
    }
    if (texture_slots != 0) {
        dkCmdBufBindTextures(cmd, DkStage_Compute, 0, textures.data(), texture_slots);
    }
    std::array<DkResHandle, backend::max_storage_slots> storages{};
    uint32_t storage_slots = 0;
    for (uint32_t i = 0; i < binding.storage_count; ++i) {
        const backend::StorageBinding& storage = binding.storages[i];
        storages[storage.slot] = dkMakeImageHandle(storage.descriptor);
        storage_slots = std::max(storage_slots, storage.slot + 1);
    }
    if (storage_slots != 0) {
        dkCmdBufBindImages(cmd, DkStage_Compute, 0, storages.data(), storage_slots);
    }
    if (binding.uniform_slot != backend::no_slot) {
        dkCmdBufBindUniformBuffer(cmd, DkStage_Compute, binding.uniform_slot,
                                  dkMemBlockGetGpuAddr(lsfg.uniform_memory) +
                                      binding.uniform_buffer * backend::uniform_buffer_stride,
                                  backend::uniform_buffer_stride);
    }
    dkCmdBufDispatchCompute(cmd, binding.groups_x, binding.groups_y, 1);
    return true;
}

// Round aw: the slot's two reports ({u64 value, u64 GPU timestamp} each: start at +8, end at +24).
constexpr uint32_t kReportSlotBytes = 64;

uint64_t MicrosSince(std::chrono::steady_clock::time_point start) {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::steady_clock::now() - start)
                                     .count());
}

void TakeSlotTimes(DkLsfg& lsfg, uint32_t slot_index) {
    if (!lsfg.report_memory) {
        return;
    }
    auto* report = reinterpret_cast<volatile uint64_t*>(
        static_cast<uint8_t*>(dkMemBlockGetCpuAddr(lsfg.report_memory)) +
        slot_index * kReportSlotBytes);
    const uint64_t start = report[1];
    const uint64_t end = report[3];
    report[1] = 0;
    report[3] = 0;
    if (start != 0 && end > start) {
        lsfg.stats.gpu_us += dkTimestampToNs(end - start) / 1000;
        ++lsfg.stats.gpu_frames;
    }
}

int GenerateImpl(DkLsfg& lsfg, DkFence* ready, DkFence* done, char* error, size_t error_size) {
    // Round ax (HW, SM3DL heavy parts at 2x: 25.6 fps with frame generation, a steady 30 without;
    // the GPU thread spent ~3.2 s of each 10 s in frame generation presents, 2 ms of it waiting for
    // a present target, the rest blocked on GPU fences): when lsfg's last frame is still on the GPU
    // the GPU is more than a frame behind, and waiting here holds up the game's next frame. This
    // frame is not generated instead: nothing is submitted or advanced (the renderer shows its real
    // frame alone and writes the next one over it in the history image, so the next call
    // interpolates from lsfg's last frame across this one), and the GPU gets lsfg's time back.
    const uint32_t last_index = (lsfg.slot_cursor + kCmdSlots - 1) % kCmdSlots;
    DkLsfg::Slot& last = lsfg.slots[last_index];
    if (last.pending && dkFenceWait(&last.fence, 0) != DkResult_Success) {
        ++lsfg.stats.skipped;
        return 0;
    }
    DkLsfg::Slot& slot = lsfg.slots[lsfg.slot_cursor];
    const uint32_t slot_index = lsfg.slot_cursor;
    lsfg.slot_cursor = (lsfg.slot_cursor + 1) % kCmdSlots;
    if (slot.pending) {
        const auto wait_start = std::chrono::steady_clock::now();
        if (dkFenceWait(&slot.fence, 1'000'000'000ll) != DkResult_Success) {
            SetError(error, error_size, "lsfg's frame before last did not finish in a second");
            return -1;
        }
        const uint64_t waited = MicrosSince(wait_start);
        lsfg.stats.slot_wait_us += waited;
        if (waited >= 100) {
            ++lsfg.stats.slot_waits;
        }
        slot.pending = false;
    }
    TakeSlotTimes(lsfg, slot_index);
    const auto record_start = std::chrono::steady_clock::now();
    const DkGpuAddr report_addr =
        lsfg.report_memory ? dkMemBlockGetGpuAddr(lsfg.report_memory) + slot_index * kReportSlotBytes
                           : 0;

    const DkCmdBuf cmd = lsfg.cmdbuf;
    dkCmdBufClear(cmd);
    dkCmdBufAddMemory(cmd, lsfg.cmd_memory, slot_index * kCmdSlotSize, kCmdSlotSize);
    if (report_addr) {
        dkCmdBufReportCounter(cmd, DkCounter_Timestamp, report_addr);
    }
    const DkGpuAddr descriptors = dkMemBlockGetGpuAddr(lsfg.descriptor_memory);
    dkCmdBufBindImageDescriptorSet(cmd, descriptors, lsfg.descriptors.image_descriptors);
    dkCmdBufBindSamplerDescriptorSet(
        cmd, descriptors + lsfg.descriptors.image_descriptors * kDescriptorSize,
        backend::sampler_descriptor_count);
    // The frame came from the renderer's queue (another channel, after its fence): the texture
    // caches may hold the history image's old contents.
    dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
    lsfg.ClearHazards();

    std::string why;
    bool recorded = true;
    for (uint32_t dispatch = 0; recorded && dispatch < lsfg.cache.graph.dispatches.size();
         ++dispatch) {
        recorded = Record(lsfg, dispatch, lsfg.frame, why);
    }
    dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
    if (report_addr) {
        dkCmdBufReportCounter(cmd, DkCounter_Timestamp, report_addr + 16);
    }
    const DkCmdList list = dkCmdBufFinishList(cmd);
    lsfg.stats.record_us += MicrosSince(record_start);
    if (!recorded) {
        SetError(error, error_size, why);
        return -1;
    }

    const auto submit_start = std::chrono::steady_clock::now();
    dkQueueWaitFence(lsfg.queue, ready);
    dkQueueSubmitCommands(lsfg.queue, list);
    // Flushed: the renderer's queue (another channel) copies the generated frames out.
    dkQueueSignalFence(lsfg.queue, done, true);
    dkQueueSignalFence(lsfg.queue, &slot.fence, false);
    dkQueueFlush(lsfg.queue);
    lsfg.stats.submit_us += MicrosSince(submit_start);
    slot.pending = true;

    lsfg.frame = (lsfg.frame + 1) % lsfg.schedule.cycle;
    ++lsfg.frames_since_reset;
    if (lsfg.frames_since_reset > lsfg.schedule.warmup_frames) {
        return static_cast<int>(lsfg.generated.size());
    }
    // Warming up: nothing to show yet, so the renderer does not wait for `done`; the history image
    // it writes next may still be read by these dispatches: wait here (a frame or two per reset).
    const auto warmup_start = std::chrono::steady_clock::now();
    dkFenceWait(&slot.fence, -1);
    lsfg.stats.warmup_wait_us += MicrosSince(warmup_start);
    slot.pending = false;
    return 0;
}

} // namespace

struct DkLsfgOpening {
    DkLsfgInfo info{};
    std::string dll;
    std::string cache;
    pthread_t thread{};
    std::atomic<bool> cancel{false};
    std::atomic<bool> finished{false};
    std::atomic<uint32_t> progress{0};
    int status{-1};
    DkLsfg* result{};
    char error[256]{};
};

namespace {

void* OpeningEntry(void* arg) {
    // libnx's pthread defaults (priority 0x3B: under the game's threads). uam's compiles are
    // serialised with dkgl's own compile thread inside uam_bridge_compile2.
    auto* job = static_cast<DkLsfgOpening*>(arg);
    job->status =
        OpenImpl(&job->info, &job->cancel, &job->progress, &job->result, job->error, sizeof(job->error));
    job->finished.store(true, std::memory_order_release);
    return nullptr;
}

bool StartThread(DkLsfgOpening* job, size_t stack) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stack);
    const bool started = pthread_create(&job->thread, &attr, &OpeningEntry, job) == 0;
    pthread_attr_destroy(&attr);
    return started;
}

} // namespace

extern "C" DkLsfgOpening* dklsfg_open_begin(const DkLsfgInfo* info) {
    g_log = info->log;
    auto* job = new (std::nothrow) DkLsfgOpening;
    if (!job) {
        return nullptr;
    }
    try {
        job->dll = info->dll_path ? info->dll_path : "";
        job->cache = info->shader_cache ? info->shader_cache : "";
    } catch (...) {
        delete job;
        return nullptr;
    }
    job->info = *info;
    job->info.dll_path = job->dll.c_str();
    job->info.shader_cache = job->cache.c_str();
    if (!StartThread(job, kOpenStack)) {
        if (!StartThread(job, kOpenStackFallback)) {
            delete job;
            return nullptr;
        }
        Logf("lsfg-deko3d: opening on a %u KiB stack (no room for %u KiB)",
             static_cast<unsigned>(kOpenStackFallback >> 10), static_cast<unsigned>(kOpenStack >> 10));
    }
    return job;
}

extern "C" int dklsfg_open_end(DkLsfgOpening* job, int wait, DkLsfg** out, char* error,
                               size_t error_size) {
    if (!wait && !job->finished.load(std::memory_order_acquire)) {
        return 0;
    }
    pthread_join(job->thread, nullptr);
    const int status = job->status;
    *out = job->result;
    if (status < 0) {
        SetError(error, error_size, job->error[0] ? job->error : "unknown error");
    }
    delete job;
    return status < 0 ? -1 : 1;
}

extern "C" void dklsfg_open_cancel(DkLsfgOpening* job) {
    if (job) {
        job->cancel.store(true, std::memory_order_relaxed);
    }
}

extern "C" uint32_t dklsfg_open_progress(const DkLsfgOpening* job) {
    return job ? job->progress.load(std::memory_order_relaxed) : 0;
}

extern "C" void dklsfg_close(DkLsfg* lsfg) {
    delete lsfg;
}

extern "C" uint32_t dklsfg_next_source(const DkLsfg* lsfg) {
    return lsfg->frame % graph::history_image_count;
}

extern "C" const DkImage* dklsfg_source_image(const DkLsfg* lsfg, uint32_t index) {
    return &lsfg->history[index % graph::history_image_count];
}

extern "C" const DkImage* dklsfg_generated_image(const DkLsfg* lsfg, uint32_t index) {
    return index < lsfg->generated.size() ? &lsfg->generated[index] : nullptr;
}

extern "C" int dklsfg_generate(DkLsfg* lsfg, DkFence* ready, DkFence* done, char* error,
                               size_t error_size) {
    try {
        return GenerateImpl(*lsfg, ready, done, error, error_size);
    } catch (const std::exception& e) {
        SetError(error, error_size, e.what());
    } catch (...) {
        SetError(error, error_size, "unknown error");
    }
    return -1;
}

extern "C" void dklsfg_take_stats(DkLsfg* lsfg, DkLsfgStats* out) {
    if (!out) {
        return;
    }
    *out = lsfg ? lsfg->stats : DkLsfgStats{};
    if (lsfg) {
        lsfg->stats = {};
    }
}

extern "C" void dklsfg_reset(DkLsfg* lsfg) {
    if (lsfg) {
        lsfg->frames_since_reset = 0;
    }
}
