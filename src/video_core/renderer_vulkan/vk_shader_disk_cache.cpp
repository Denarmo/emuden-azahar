// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <nihstro/shader_binary.h>

#include "common/common_paths.h"
#include "common/file_util.h"
#include "common/scm_rev.h"
#include "common/settings.h"
#include "common/static_lru_cache.h"
#include "common/zstd_compression.h"
#include "core/core.h"
#include "core/file_sys/layered_fs.h"
#include "core/file_sys/romfs_reader.h"
#include "core/loader/loader.h"
#include "video_core/pica/regs_internal.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_shader_disk_cache.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/shader/generator/glsl_fs_shader_gen.h"
#include "video_core/shader/generator/glsl_shader_gen.h"
#include "video_core/shader/generator/shader_gen.h"
#include "video_core/shader/generator/spv_fs_shader_gen.h"

#define MALFORMED_DISK_CACHE                                                                       \
    do {                                                                                           \
        LOG_ERROR(Render_Vulkan, "Malformed disk shader cache");                                   \
        cleanup_on_error();                                                                        \
        return false;                                                                              \
    } while (0)

// Enable to debug when new cache objects are created.
// #define ENABLE_LOG_NEW_OBJECT

#ifdef ENABLE_LOG_NEW_OBJECT
#define LOG_NEW_OBJECT LOG_DEBUG
#else
#define LOG_NEW_OBJECT(...) ((void)0)
#endif

namespace Vulkan {

using namespace Pica::Shader::Generator;
using namespace Pica::Shader;

static VideoCore::DiskResourceLoadCallback MakeThrottledCallback(
    VideoCore::DiskResourceLoadCallback original) {

    if (!original)
        return nullptr;

    auto last_call = std::chrono::steady_clock::now() - std::chrono::milliseconds(10);

    return [original, last_call](VideoCore::LoadCallbackStage stage, std::size_t current,
                                 std::size_t total, const std::string& name) mutable {
        const auto now = std::chrono::steady_clock::now();
        if (now - last_call >= std::chrono::milliseconds(10)) {
            last_call = now;
            original(stage, current, total, name);
        }
    };
}

void ShaderDiskCache::Init(const std::atomic_bool& stop_loading,
                           const VideoCore::DiskResourceLoadCallback& callback) {

    if (!Settings::values.use_disk_shader_cache)
        return;

    auto new_callback = MakeThrottledCallback(callback);

    if (!stop_loading && !InitVSCache(stop_loading, new_callback)) {
        RecreateCache(vs_cache, CacheFileType::VS_CACHE);
    }
    if (!stop_loading && !InitFSCache(stop_loading, new_callback)) {
        RecreateCache(fs_cache, CacheFileType::FS_CACHE);
    }
    if (!stop_loading && !InitGSCache(stop_loading, new_callback)) {
        RecreateCache(gs_cache, CacheFileType::GS_CACHE);
    }
    if (!stop_loading && !InitPLCache(stop_loading, new_callback)) {
        RecreateCache(pl_cache, CacheFileType::PL_CACHE);
    }
}

std::optional<std::pair<u64, Shader* const>> ShaderDiskCache::UseProgrammableVertexShader(
    const Pica::RegsInternal& regs, Pica::ShaderSetup& setup, const VertexLayout& layout) {

    PicaVSConfig config{regs, setup};

    // Transfer vertex attributes to the VS config
    config.state.used_input_vertex_attributes = layout.attribute_count;
    for (u32 i = 0; i < layout.attribute_count; i++) {
        auto& dst = config.state.input_vertex_attributes[i];
        const auto& src = layout.attributes[i];

        dst.location = src.location;
        dst.type = static_cast<u8>(src.type.Value());
        dst.size = src.size;
    }

    const auto config_hash = config.Hash();

    const auto [iter_config, new_config] = programmable_vertex_map.try_emplace(config_hash);
    if (new_config) {

        LOG_NEW_OBJECT(Render_Vulkan, "New VS config {:016X}", config_hash);

        ExtraVSConfig extra_config = parent.CalcExtraConfig(config);

        auto program =
            Common::HashableString(GLSL::GenerateVertexShader(setup, config, extra_config));

        if (program.empty()) {
            LOG_ERROR(Render_Vulkan, "Failed to retrieve programmable vertex shader");
            programmable_vertex_map.erase(config_hash);
            return {};
        }

        const u64 spirv_id = program.Hash();

        auto [iter_prog, new_program] =
            programmable_vertex_cache.try_emplace(spirv_id, parent.instance);
        auto& shader = iter_prog->second;

        if (new_program) {
            LOG_NEW_OBJECT(Render_Vulkan, "New VS SPIRV {:016X}", spirv_id);

            shader.program = std::move(program);
            const vk::Device device = parent.instance.GetDevice();
            parent.shader_workers.QueueWork([device, &shader, this, spirv_id] {
                auto spirv = CompileGLSL(shader.program, vk::ShaderStageFlagBits::eVertex);
                AppendVSSPIRV(vs_cache, spirv, spirv_id);
                shader.program.clear();
                shader.module = CompileSPV(spirv, device);
                shader.MarkDone();
            });
        }

        AppendVSConfigProgram(vs_cache, config, setup, config_hash, spirv_id);

        iter_config->second = &shader;
    }

    Shader* const shader{iter_config->second};
    if (!shader) {
        LOG_ERROR(Render_Vulkan, "Failed to retrieve programmable vertex shader");
        return {};
    }

    return std::make_pair(config_hash, shader);
}

std::optional<std::pair<u64, Shader* const>> ShaderDiskCache::UseFragmentShader(
    const Pica::RegsInternal& regs, const Pica::Shader::UserConfig& user) {

    const FSConfig fs_config{regs};
    const auto fs_config_hash = fs_config.Hash();
    const auto [it, new_shader] = fragment_shaders.try_emplace(fs_config_hash, parent.instance);
    auto& shader = it->second;

    if (new_shader) {
        LOG_NEW_OBJECT(Render_Vulkan, "New FS config {:016X}", fs_config_hash);

        parent.shader_workers.QueueWork([fs_config, user, this, &shader, fs_config_hash]() {
            std::vector<u32> spirv;
            const bool use_spirv = parent.profile.vk_use_spirv_generator;
            if (use_spirv && !fs_config.UsesSpirvIncompatibleConfig()) {
                spirv = SPIRV::GenerateFragmentShader(fs_config, parent.profile);
                shader.module = CompileSPV(spirv, parent.instance.GetDevice());
            } else {
                const std::string code =
                    GLSL::GenerateFragmentShader(fs_config, user, parent.profile);
                spirv = CompileGLSL(code, vk::ShaderStageFlagBits::eFragment);
                shader.module = CompileSPV(spirv, parent.instance.GetDevice());
            }
            shader.MarkDone();

            if (user.IsCacheable()) {
                // Only cache to disk if the user config is cacheable
                AppendFSSPIRV(fs_cache, spirv, fs_config_hash);
                FSConfigEntry entry{.version = FSConfigEntry::EXPECTED_VERSION,
                                    .fs_config = fs_config};
                AppendFSConfig(fs_cache, entry, fs_config_hash);
            }
        });
    }

    return std::make_pair(fs_config_hash, &shader);
}

std::optional<std::pair<u64, Shader* const>> ShaderDiskCache::UseFixedGeometryShader(
    const Pica::RegsInternal& regs) {

    const PicaFixedGSConfig gs_config{regs};
    const auto gs_config_hash = gs_config.Hash();

    if (!parent.instance.UseGeometryShaders() ||
        parent.instance.IsFragmentShaderBarycentricSupported()) {
        // Even if we don't support geometry shaders, we still need to cache them
        // so that the shader cache is transferable. There is no need to cache
        // or build the SPIRV.

        if (known_geometry_shaders.emplace(gs_config_hash).second) {
            GSConfigEntry entry{
                .version = GSConfigEntry::EXPECTED_VERSION,
                .gs_config = gs_config,
            };
            AppendGSConfig(gs_cache, entry, gs_config_hash);
        }

        return std::make_pair(gs_config_hash, nullptr);
    } else {
        auto [it, new_shader] = fixed_geometry_shaders.try_emplace(gs_config_hash, parent.instance);
        auto& shader = it->second;

        if (new_shader) {
            LOG_NEW_OBJECT(Render_Vulkan, "New GS config {:016X}", gs_config_hash);

            parent.shader_workers.QueueWork([gs_config, this, &shader, gs_config_hash]() {
                ExtraFixedGSConfig extra;
                extra.use_clip_planes = parent.profile.has_clip_planes;
                extra.separable_shader = true;

                const auto code = GLSL::GenerateFixedGeometryShader(gs_config, extra);
                const auto spirv = CompileGLSL(code, vk::ShaderStageFlagBits::eGeometry);
                shader.module = CompileSPV(spirv, parent.instance.GetDevice());
                shader.MarkDone();

                AppendGSSPIRV(gs_cache, spirv, gs_config_hash);
                GSConfigEntry entry{
                    .version = GSConfigEntry::EXPECTED_VERSION,
                    .gs_config = gs_config,
                };
                AppendGSConfig(gs_cache, entry, gs_config_hash);
            });
        }

        return std::make_pair(gs_config_hash, &shader);
    }
}

GraphicsPipeline* ShaderDiskCache::GetPipeline(const PipelineInfo& info) {

    u64 hash = info.Hash();
    u64 optimized_hash = info.state.OptimizedHash(parent.instance);

    auto [it, new_pipeline] = graphics_pipelines.try_emplace(optimized_hash);
    if (new_pipeline) {
        if (!parent.instance.UseGeometryShaders() ||
            parent.instance.IsFragmentShaderBarycentricSupported()) {
            // If we don't need geometry shaders disable
            // them before building the pipeline. It's done here
            // so that the shader ID could be hashed and saved with
            // the pipeline info so that it is transferable.
            parent.UseTrivialGeometryShader();
        }
        it.value() = std::make_unique<GraphicsPipeline>(
            parent.instance, parent.renderpass_cache, info, *parent.driver_pipeline_cache,
            *parent.pipeline_layout, parent.current_shaders, &parent.pipeline_workers,
            &parent.pipelines_built_since_save);
    }

    if (known_graphic_pipelines.emplace(hash).second) {
        LOG_NEW_OBJECT(Render_Vulkan, "New Pipeline {:016X}", hash);

        PLConfigEntry entry{
            .version = PLConfigEntry::EXPECTED_VERSION,
            .pl_info = info.state,
        };

        AppendPLConfig(pl_cache, entry, hash);
    }

    return it.value().get();
}

void ShaderDiskCache::WaitLoadCachedPipelines(const std::atomic_bool& stop_loading,
                                              const VideoCore::DiskResourceLoadCallback& callback) {
    const std::size_t total = loaded_cached_pipelines.size();
    if (total == 0) {
        return;
    }
    if (callback) {
        callback(VideoCore::LoadCallbackStage::Build, 0, total, "Pipeline");
    }
    std::size_t done = 0;
    for (GraphicsPipeline* const pipeline : loaded_cached_pipelines) {
        if (stop_loading) {
            break;
        }
        pipeline->WaitDone();
        ++done;
        if (callback) {
            callback(VideoCore::LoadCallbackStage::Build, done, total, "Pipeline");
        }
    }
    if (!stop_loading) {
        loaded_cached_pipelines.clear();
    }
}

ShaderDiskCache::SourceFileCacheVersionHash ShaderDiskCache::GetSourceFileCacheVersionHash() {
    SourceFileCacheVersionHash hash{};
    const std::size_t length = std::min(std::strlen(Common::g_shader_cache_version), hash.size());
    std::memcpy(hash.data(), Common::g_shader_cache_version, length);
    return hash;
}

ShaderDiskCache::CacheEntry ShaderDiskCache::CacheFile::ReadFirst() {
    return ReadAt(0);
}

ShaderDiskCache::CacheEntry ShaderDiskCache::CacheFile::ReadNext(const CacheEntry& previous) {
    if (!previous.valid)
        return CacheEntry();

    return ReadAt(previous.position + previous.header.entry_size);
}

std::pair<size_t, ShaderDiskCache::CacheEntry::CacheEntryHeader>
ShaderDiskCache::CacheFile::ReadNextHeader(
    const ShaderDiskCache::CacheEntry::CacheEntryHeader& previous, size_t previous_position) {

    size_t new_pos = previous_position + previous.entry_size;

    return {new_pos, ReadAtHeader(new_pos)};
}

ShaderDiskCache::CacheEntry::CacheEntryHeader ShaderDiskCache::CacheFile::ReadAtHeader(
    size_t position) {

    CacheEntry::CacheEntryHeader header;

    if (!ReadFromFileCached(&header, position, sizeof(header))) {
        return CacheEntry::CacheEntryHeader();
    }

    return header;
}

ShaderDiskCache::CacheEntry ShaderDiskCache::CacheFile::ReadAt(size_t position) {
    CacheEntry res{};
    res.position = position;

    constexpr u32 headers_size =
        sizeof(CacheEntry::CacheEntryHeader) + sizeof(CacheEntry::CacheEntryFooter);

    res.header = ReadAtHeader(position);

    if (res.header.Valid()) {

        // We have everything validated, read the data.
        u32 payload_size = res.header.entry_size - headers_size;
        std::vector<u8> payload(payload_size);

        if (ReadFromFileCached(payload.data(), (position + sizeof(CacheEntry::CacheEntryHeader)),
                               payload_size)) {
            // Decompress data if needed
            if (res.header.zstd_compressed) {
                if (Common::Compression::GetDecompressedSize(payload) <
                    CacheEntry::MAX_ENTRY_SIZE) {
                    res.data = Common::Compression::DecompressDataZSTD(payload);
                    res.valid = true;
                }
            } else {
                res.data = std::move(payload);
                res.valid = true;
            }
        }
    }
    return res;
}

size_t ShaderDiskCache::CacheFile::GetTotalEntries() {
    if (!file.IsGood()) {
        next_entry_id = SIZE_MAX;
        file_size = 0;
        return next_entry_id;
    }

    if (next_entry_id != SIZE_MAX) {
        return next_entry_id;
    }

    file_size = file.GetSize();
    if (file_size == 0) {
        next_entry_id = 0;
        return next_entry_id;
    }

    CacheEntry::CacheEntryFooter footer{};

    if (file.ReadAtArray(&footer, 1, file_size - sizeof(footer)) == sizeof(footer) &&
        footer.version == CacheEntry::CacheEntryFooter::ENTRY_VERSION) {
        next_entry_id = footer.entry_id + 1;
    } else {
        file_size = 0;
        return SIZE_MAX;
    }

    return next_entry_id;
}

void ShaderDiskCache::CacheFile::Append(CacheEntryType type, u64 id, std::span<const u8> data,
                                        bool compress) {
    if (curr_mode != CacheOpMode::APPEND) {
        return;
    }

    std::vector<u8> copy_data(data.begin(), data.end());

    append_worker.QueueWork([this, type, id, compress, data = std::move(copy_data)]() {
        if (next_entry_id == SIZE_MAX || !file.IsGood()) {
            return;
        }

        std::span<const u8> data_final;
        std::vector<u8> data_compress;

        CacheEntry::CacheEntryHeader header{};
        CacheEntry::CacheEntryFooter footer{};

        constexpr u32 headers_size =
            sizeof(CacheEntry::CacheEntryHeader) + sizeof(CacheEntry::CacheEntryFooter);

        if (compress) {
            data_compress = Common::Compression::CompressDataZSTDDefault(data);
            data_final = data_compress;
            header.zstd_compressed.Assign(true);
        } else {
            data_final = data;
        }
        header.entry_version = CacheEntry::CacheEntryHeader::ENTRY_VERSION;
        footer.version.Assign(CacheEntry::CacheEntryFooter::ENTRY_VERSION);
        header.entry_size = footer.entry_size = data_final.size() + headers_size;
        footer.entry_id.Assign(next_entry_id++);

        header.type = type;
        header.id = id;

        std::vector<u8> out_data(data_final.size() + headers_size);
        memcpy(out_data.data(), &header, sizeof(header));
        memcpy(out_data.data() + sizeof(header), data_final.data(), data_final.size());
        memcpy(out_data.data() + sizeof(header) + data_final.size(), &footer, sizeof(footer));

        file.WriteBytes(out_data.data(), out_data.size());
        if (file.IsGood()) {
            file.Flush();
        }
    });
}

bool ShaderDiskCache::CacheFile::SwitchMode(CacheOpMode mode) {
    if (curr_mode == mode) {
        return true;
    }
    if (curr_mode == CacheOpMode::APPEND) {
        append_worker.WaitForRequests();
    }

    switch (mode) {
    case CacheOpMode::READ: {
        next_entry_id = SIZE_MAX; // Force reading entries again
        cached_file_data_start = 0;
        cached_file_data.clear();
        file = FileUtil::IOFile(filepath, "rb");
        bool is_open = file.IsGood();
        if (is_open) {
            GetTotalEntries();
        }
        curr_mode = mode;
        return is_open;
    }
    case CacheOpMode::APPEND: {
        if (!SwitchMode(CacheOpMode::READ)) {
            curr_mode = mode;
            return false;
        }
        file.Close();
        cached_file_data_start = 0;
        cached_file_data.clear();
        curr_mode = mode;
        if (next_entry_id == SIZE_MAX) {
            // Cannot append if getting total items fails
            return false;
        }

        file = FileUtil::IOFile(filepath, "ab");
        return file.IsGood();
    }
    case CacheOpMode::DELETE: {
        next_entry_id = SIZE_MAX;
        cached_file_data_start = 0;
        cached_file_data.clear();
        file.Close();
        curr_mode = mode;
        return FileUtil::Delete(filepath);
    }
    case CacheOpMode::RECREATE: {
        if (!SwitchMode(CacheOpMode::DELETE)) {
            return false;
        }
        if (!FileUtil::CreateEmptyFile(filepath)) {
            return false;
        }
        return SwitchMode(CacheOpMode::APPEND);
    }
    default:
        UNREACHABLE();
    }
    return false;
}

bool ShaderDiskCache::CacheFile::ReadFromFileCached(void* dst, size_t position, size_t size) {
    if (!dst || position + size > file_size) {
        return false;
    }

    size_t offset = position - cached_file_data_start;
    if (position < cached_file_data_start || offset > cached_file_data.size() ||
        size > cached_file_data.size() - offset) {
        if (size > CacheEntry::MAX_ENTRY_SIZE) {
            return false;
        }

        size_t to_read = std::min<size_t>(CacheEntry::MAX_ENTRY_SIZE, file_size - position);

        cached_file_data_start = position;
        cached_file_data.resize(to_read);

        if (file.ReadAtBytes(cached_file_data.data(), to_read, position) != to_read) {
            return false;
        }

        offset = 0;
    }

    std::memcpy(dst, cached_file_data.data() + offset, size);
    return true;
}

std::string ShaderDiskCache::GetVSFile(u64 title_id, bool is_temp) const {
    return parent.GetTransferableDir() + DIR_SEP + fmt::format("{:016X}_vs", title_id) +
           (is_temp ? "_temp" : "") + ".vkch";
}

std::string ShaderDiskCache::GetFSFile(u64 title_id, bool is_temp) const {
    return parent.GetTransferableDir() + DIR_SEP + fmt::format("{:016X}_fs", title_id) +
           (is_temp ? "_temp" : "") + ".vkch";
}

std::string ShaderDiskCache::GetGSFile(u64 title_id, bool is_temp) const {
    return parent.GetTransferableDir() + DIR_SEP + fmt::format("{:016X}_gs", title_id) +
           (is_temp ? "_temp" : "") + ".vkch";
}

std::string ShaderDiskCache::GetPLFile(u64 title_id, bool is_temp) const {
    return parent.GetTransferableDir() + DIR_SEP + fmt::format("{:016X}_pl", title_id) +
           (is_temp ? "_temp" : "") + ".vkch";
}

std::string ShaderDiskCache::GetRomVSDoneFile(u64 title_id) const {
    return parent.GetTransferableDir() + DIR_SEP + fmt::format("{:016X}_romvs.done", title_id);
}

bool ShaderDiskCache::RecreateCache(CacheFile& file, CacheFileType type) {
    file.SwitchMode(CacheFile::CacheOpMode::RECREATE);

    std::array<char, 0x20> build_name{};
    size_t name_len = std::strlen(Common::g_build_fullname);
    memcpy(build_name.data(), Common::g_build_fullname, std::min(name_len, build_name.size()));

    auto get_hash = [](CacheFileType type) {
        switch (type) {
        case CacheFileType::VS_CACHE:
            return PicaVSConfigState::StructHash();
        case CacheFileType::FS_CACHE:
            return FSConfig::StructHash();
        case CacheFileType::GS_CACHE:
            return PicaGSConfigState::StructHash();
        case CacheFileType::PL_CACHE:
            return StaticPipelineInfo::StructHash();
        default:
            UNREACHABLE();
            return u64{};
        };
    };

    FileInfoEntry entry{
        .cache_magic = FileInfoEntry::CACHE_FILE_MAGIC,
        .file_version = FileInfoEntry::CACHE_FILE_VERSION,
        .config_struct_hash = get_hash(type),
        .file_type = type,
        .source_hash = GetSourceFileCacheVersionHash(),
        .build_name = build_name,
        .profile = parent.profile,
    };

    file.Append(CacheEntryType::FILE_INFO, 0, entry, false);
    return true;
}

bool ShaderDiskCache::InitVSCache(const std::atomic_bool& stop_loading,
                                  const VideoCore::DiskResourceLoadCallback& callback) {
    std::vector<size_t> pending_configs;
    std::unordered_map<u64, size_t> pending_programs;
    std::unique_ptr<Pica::ShaderSetup> shader_setup;
    std::unique_ptr<CacheFile> regenerate_file;

    auto cleanup_on_error = [&]() {
        programmable_vertex_cache.clear();
        programmable_vertex_map.clear();
        known_vertex_programs.clear();
        if (regenerate_file) {
            regenerate_file->SwitchMode(CacheFile::CacheOpMode::DELETE);
        }
    };

    LOG_INFO(Render_Vulkan, "Loading VS disk shader cache for title {:016X}", title_id);

    vs_cache.SetFilePath(GetVSFile(title_id, false));

    if (!vs_cache.SwitchMode(CacheFile::CacheOpMode::READ)) {
        LOG_INFO(Render_Vulkan, "Missing VS disk shader cache for title {:016X}", title_id);
        cleanup_on_error();
        return false;
    }

    u32 tot_entries = vs_cache.GetTotalEntries();
    auto curr = vs_cache.ReadFirst();
    if (!curr.Valid() || curr.Type() != CacheEntryType::FILE_INFO) {
        MALFORMED_DISK_CACHE;
    }

    const FileInfoEntry* file_info = curr.Payload<FileInfoEntry>();
    if (!file_info || file_info->cache_magic != FileInfoEntry::CACHE_FILE_MAGIC ||
        file_info->file_version != FileInfoEntry::CACHE_FILE_VERSION ||
        file_info->file_type != CacheFileType::VS_CACHE) {
        MALFORMED_DISK_CACHE;
    }

    if (file_info->config_struct_hash != PicaVSConfigState::StructHash()) {
        LOG_ERROR(Render_Vulkan,
                  "Cache was created for a different PicaVSConfigState, resetting...");
        cleanup_on_error();
        return false;
    }

    if (file_info->source_hash != GetSourceFileCacheVersionHash()) {
        LOG_INFO(Render_Vulkan, "Cache contains old vertex program, cache needs regeneration.");
        regenerate_file = std::make_unique<CacheFile>(GetVSFile(title_id, true));
    }

    if (file_info->profile != parent.profile && !regenerate_file) {
        LOG_INFO(Render_Vulkan,
                 "Cache has driver and user settings mismatch, cache needs regeneration.");
        regenerate_file = std::make_unique<CacheFile>(GetVSFile(title_id, true));
    }

    if (regenerate_file) {
        RecreateCache(*regenerate_file, CacheFileType::VS_CACHE);
    }

    CacheEntry::CacheEntryHeader curr_header = curr.Header();
    size_t curr_offset = curr.Position();

    size_t tot_callback_index = tot_entries > 0 ? (tot_entries - 1) : 0;
    std::atomic<size_t> current_callback_index{0};
    std::mutex callback_mutex;
    const auto report_progress = [&](std::size_t inc = 1) {
        const size_t idx = current_callback_index.fetch_add(inc, std::memory_order_relaxed);
        if (callback) {
            std::scoped_lock lock(callback_mutex);
            callback(VideoCore::LoadCallbackStage::Build, idx, tot_callback_index, "Vertex Shader");
        }
    };

    struct SpirvLoadJob {
        u64 id{};
        std::vector<u8> bytes;
        vk::ShaderModule module{};
    };
    std::vector<SpirvLoadJob> spirv_jobs;

    // Scan the entire file first, while keeping track of configs and programs.
    // SPIRV entries are queued and compiled in parallel on shader_workers.
    for (int i = 1; i < tot_entries; i++) {

        if (stop_loading) {
            cleanup_on_error();
            return true;
        }

        std::tie(curr_offset, curr_header) = vs_cache.ReadNextHeader(curr_header, curr_offset);

        if (!curr_header.Valid()) {
            MALFORMED_DISK_CACHE;
        }

        LOG_DEBUG(Render_Vulkan, "Processing ID: {:016X} (type {})", curr_header.Id(),
                  curr_header.Type());

        if (curr_header.Type() == CacheEntryType::VS_CONFIG) {
            pending_configs.push_back(curr_offset);
        } else if (curr_header.Type() == CacheEntryType::VS_PROGRAM) {
            pending_programs.try_emplace(curr_header.Id(), curr_offset);

            // We won't use this entry sequentially again, so report progress.
            report_progress();
        } else if (curr_header.Type() == CacheEntryType::VS_SPIRV) {

            // Only use SPIRV entries if we are not regenerating the cache, as the driver or
            // user settings do not match, which could lead to different SPIRV.
            // These will be re-created from the cached config and programs later.
            if (!regenerate_file) {
                LOG_DEBUG(Render_Vulkan, "    processing SPIRV.");

                curr = vs_cache.ReadAt(curr_offset);
                if (!curr.Valid() || curr.Type() != CacheEntryType::VS_SPIRV) {
                    MALFORMED_DISK_CACHE;
                }

                const auto data_span = curr.Data();
                if (!data_span.empty() &&
                    programmable_vertex_cache.find(curr.Id()) == programmable_vertex_cache.end()) {
                    SpirvLoadJob job;
                    job.id = curr.Id();
                    job.bytes.assign(data_span.begin(), data_span.end());
                    spirv_jobs.push_back(std::move(job));
                }
            } else {
                report_progress();
            }
        } else {
            MALFORMED_DISK_CACHE;
        }
    }

    if (!spirv_jobs.empty()) {
        for (auto& job : spirv_jobs) {
            parent.shader_workers.QueueWork([this, &job, &stop_loading, &report_progress] {
                if (!stop_loading && job.bytes.size() >= sizeof(u32)) {
                    const auto spirv = std::span<const u32>(
                        reinterpret_cast<const u32*>(job.bytes.data()),
                        job.bytes.size() / sizeof(u32));
                    job.module = CompileSPV(spirv, parent.instance.GetDevice());
                }
                report_progress();
            });
        }
        parent.shader_workers.WaitForRequests();
        if (stop_loading) {
            for (auto& job : spirv_jobs) {
                if (job.module) {
                    parent.instance.GetDevice().destroyShaderModule(job.module);
                }
            }
            cleanup_on_error();
            return true;
        }
        for (auto& job : spirv_jobs) {
            if (!job.module) {
                LOG_ERROR(Render_Vulkan, "Unexpected program compilation failure");
                continue;
            }
            auto [iter_prog, new_program] =
                programmable_vertex_cache.try_emplace(job.id, parent.instance);
            if (new_program) {
                iter_prog->second.module = job.module;
                iter_prog->second.MarkDone();
            } else {
                parent.instance.GetDevice().destroyShaderModule(job.module);
            }
        }
    }

    // Once we have all the shader instances created from SPIRV, we can link them to the VS configs.
    LOG_DEBUG(Render_Vulkan, "Linking with config entries.");

    // Mmultiple config entries may point to the same program entry. We could load all program
    // entries to memory to prevent having to read them from disk on every config entry, but program
    // entries are pretty big (around 50KB each). A LRU cache is a middle point between disk access
    // and memory usage.
    std::unique_ptr<Common::StaticLRUCache<u64, VSProgramEntry, 10>> program_lru =
        std::make_unique<Common::StaticLRUCache<u64, VSProgramEntry, 10>>();

    for (auto& offset : pending_configs) {
        if (stop_loading) {
            cleanup_on_error();
            return true;
        }

        report_progress();

        curr = vs_cache.ReadAt(offset);
        const VSConfigEntry* entry;

        if (!curr.Valid() || curr.Type() != CacheEntryType::VS_CONFIG ||
            !(entry = curr.Payload<VSConfigEntry>()) ||
            entry->version != VSConfigEntry::EXPECTED_VERSION) {
            MALFORMED_DISK_CACHE;
        }

        if (curr.Id() != entry->vs_config.Hash()) {
            LOG_ERROR(Render_Vulkan, "Unexpected PicaVSConfig hash mismatch");
            continue;
        }

        LOG_DEBUG(Render_Vulkan, "Linking {:016X}.", curr.Id());

        auto [iter_config, new_config] = programmable_vertex_map.try_emplace(curr.Id());
        if (new_config) {
            // New config entry, usually always taken unless there is duplicate entries on the cache
            // for some reason.

            // We cannot trust the SPIRV entry ID anymore if we are regenerating.
            auto shader_it = regenerate_file
                                 ? programmable_vertex_cache.end()
                                 : programmable_vertex_cache.find(entry->spirv_entry_id);
            if (shader_it != programmable_vertex_cache.end()) {
                // The config entry uses a SPIRV entry that was already compiled (this is the usual
                // path when the cache doesn't need to be re-generated).

                LOG_DEBUG(Render_Vulkan, "    linked with existing SPIRV {:016X}.",
                          entry->spirv_entry_id);

                iter_config->second = &shader_it->second;
                known_vertex_programs.emplace(entry->program_entry_id).second;
            } else {
                // Cached SPIRV not found, need to recompile.

                // Search program entry in a LRU first, to prevent having to read from the cache
                // file on each separate config entry.
                auto [found, program_lru_entry] = program_lru->request(entry->program_entry_id);
                if (!found) {
                    LOG_DEBUG(Render_Vulkan, "    reading program {:016X}.",
                              entry->program_entry_id);

                    // Program not on the LRU, need to read it from cache file
                    auto program_it = pending_programs.find(entry->program_entry_id);
                    if (program_it == pending_programs.end()) {
                        // Program code not in disk cache, should never happen.
                        LOG_ERROR(Render_Vulkan, "Missing program code for config entry");
                        programmable_vertex_map.erase(iter_config);
                        continue;
                    }

                    auto program_cache_entry = vs_cache.ReadAt(program_it->second);
                    const VSProgramEntry* program_entry;

                    if (!program_cache_entry.Valid() ||
                        program_cache_entry.Type() != CacheEntryType::VS_PROGRAM ||
                        !(program_entry = program_cache_entry.Payload<VSProgramEntry>()) ||
                        program_entry->version != VSProgramEntry::EXPECTED_VERSION) {
                        MALFORMED_DISK_CACHE;
                    }

                    program_lru_entry = *program_entry;

                    bool new_program =
                        known_vertex_programs.emplace(entry->program_entry_id).second;

                    if (new_program && regenerate_file) {
                        // When regenerating, only append if it's a new program entry not seen
                        // before.
                        AppendVSProgram(*regenerate_file, program_lru_entry,
                                        entry->program_entry_id);
                    }
                }

                // Recompile SPIRV from config and program now.
                LOG_DEBUG(Render_Vulkan, "    using program {:016X}.", entry->program_entry_id);

                shader_setup = std::make_unique<Pica::ShaderSetup>();
                shader_setup->UpdateProgramCode(program_lru_entry.program_code,
                                                program_lru_entry.program_len);
                shader_setup->UpdateSwizzleData(program_lru_entry.swizzle_code,
                                                program_lru_entry.swizzle_len);
                shader_setup->DoProgramCodeFixup();

                if (entry->vs_config.state.program_hash != shader_setup->GetProgramCodeHash() ||
                    entry->vs_config.state.swizzle_hash != shader_setup->GetSwizzleDataHash()) {
                    LOG_ERROR(Render_Vulkan, "Unexpected ShaderSetup hash mismatch");
                    programmable_vertex_map.erase(iter_config);
                    continue;
                }

                ExtraVSConfig extra_config = parent.CalcExtraConfig(entry->vs_config);

                auto program_glsl = Common::HashableString(
                    GLSL::GenerateVertexShader(*shader_setup, entry->vs_config, extra_config));
                if (program_glsl.empty()) {
                    LOG_ERROR(Render_Vulkan, "Failed to retrieve programmable vertex shader");
                    programmable_vertex_map.erase(iter_config);
                    continue;
                }

                const u64 spirv_id = program_glsl.Hash();

                auto [iter_prog, new_spirv] =
                    programmable_vertex_cache.try_emplace(spirv_id, parent.instance);

                LOG_DEBUG(Render_Vulkan, "    processing SPIRV.");

                if (new_spirv) {
                    LOG_DEBUG(Render_Vulkan, "    compiling SPIRV.");

                    auto spirv = CompileGLSL(program_glsl, vk::ShaderStageFlagBits::eVertex);

                    iter_prog->second.module = CompileSPV(spirv, parent.instance.GetDevice());
                    iter_prog->second.MarkDone();

                    if (regenerate_file) {
                        // If we are regenerating, save the new spirv to disk.
                        AppendVSSPIRV(*regenerate_file, spirv, spirv_id);
                    }
                }

                if (regenerate_file) {
                    // If we are regenerating, save the config entry to the cache. We need to make a
                    // copy first because it's possible the SPIRV id has changed and we need to
                    // adjust it.
                    std::unique_ptr<VSConfigEntry> entry_copy =
                        std::make_unique<VSConfigEntry>(*entry);
                    entry_copy->spirv_entry_id = spirv_id;
                    AppendVSConfig(*regenerate_file, *entry_copy, curr.Id());
                }

                // Asign the SPIRV shader to the config
                iter_config->second = &iter_prog->second;

                LOG_DEBUG(Render_Vulkan, "    linked with SPIRV {:016X}.", entry->spirv_entry_id);
            }
        }
    }

    if (regenerate_file) {
        // If we are regenerating, replace the old file with the new one.
        vs_cache.SwitchMode(CacheFile::CacheOpMode::DELETE);
        regenerate_file.reset();
        FileUtil::Rename(GetVSFile(title_id, true), GetVSFile(title_id, false));
    }

    // Switch to append mode to receive new entries.
    return vs_cache.SwitchMode(CacheFile::CacheOpMode::APPEND);
}

bool ShaderDiskCache::InitFSCache(const std::atomic_bool& stop_loading,
                                  const VideoCore::DiskResourceLoadCallback& callback) {
    std::vector<std::pair<u64, size_t>> pending_configs;
    std::unique_ptr<CacheFile> regenerate_file;

    auto cleanup_on_error = [&]() {
        fragment_shaders.clear();
        if (regenerate_file) {
            regenerate_file->SwitchMode(CacheFile::CacheOpMode::DELETE);
        }
    };

    LOG_INFO(Render_Vulkan, "Loading FS disk shader cache for title {:016X}", title_id);

    fs_cache.SetFilePath(GetFSFile(title_id, false));

    if (!fs_cache.SwitchMode(CacheFile::CacheOpMode::READ)) {
        LOG_INFO(Render_Vulkan, "Missing FS disk shader cache for title {:016X}", title_id);
        cleanup_on_error();
        return false;
    }

    u32 tot_entries = fs_cache.GetTotalEntries();
    auto curr = fs_cache.ReadFirst();
    if (!curr.Valid() || curr.Type() != CacheEntryType::FILE_INFO) {
        MALFORMED_DISK_CACHE;
    }

    const FileInfoEntry* file_info = curr.Payload<FileInfoEntry>();
    if (!file_info || file_info->cache_magic != FileInfoEntry::CACHE_FILE_MAGIC ||
        file_info->file_version != FileInfoEntry::CACHE_FILE_VERSION ||
        file_info->file_type != CacheFileType::FS_CACHE) {
        MALFORMED_DISK_CACHE;
    }

    if (file_info->config_struct_hash != FSConfig::StructHash()) {
        LOG_ERROR(Render_Vulkan, "Cache was created for a different FSConfig, resetting...");
        cleanup_on_error();
        return false;
    }

    if (file_info->source_hash != GetSourceFileCacheVersionHash()) {
        LOG_INFO(Render_Vulkan, "Cache contains old fragment program, cache needs regeneration.");
        regenerate_file = std::make_unique<CacheFile>(GetFSFile(title_id, true));
    }

    if (file_info->profile != parent.profile && !regenerate_file) {
        LOG_INFO(Render_Vulkan,
                 "Cache has driver and user settings mismatch, cache needs regeneration.");
        regenerate_file = std::make_unique<CacheFile>(GetFSFile(title_id, true));
    }

    if (regenerate_file) {
        RecreateCache(*regenerate_file, CacheFileType::FS_CACHE);
    }

    CacheEntry::CacheEntryHeader curr_header = curr.Header();
    size_t curr_offset = curr.Position();

    size_t tot_callback_index = tot_entries > 0 ? (tot_entries - 1) : 0;
    std::atomic<size_t> current_callback_index{0};
    std::mutex callback_mutex;
    const auto report_progress = [&](std::size_t inc = 1) {
        const size_t idx = current_callback_index.fetch_add(inc, std::memory_order_relaxed);
        if (callback) {
            std::scoped_lock lock(callback_mutex);
            callback(VideoCore::LoadCallbackStage::Build, idx, tot_callback_index,
                     "Fragment Shader");
        }
    };

    struct SpirvLoadJob {
        u64 id{};
        std::vector<u8> bytes;
        vk::ShaderModule module{};
    };
    std::vector<SpirvLoadJob> spirv_jobs;

    // Scan the entire file first, while keeping track of configs.
    // SPIRV entries are compiled in parallel on shader_workers.
    for (int i = 1; i < tot_entries; i++) {
        if (stop_loading) {
            cleanup_on_error();
            return true;
        }

        std::tie(curr_offset, curr_header) = fs_cache.ReadNextHeader(curr_header, curr_offset);

        if (!curr_header.Valid()) {
            MALFORMED_DISK_CACHE;
        }

        LOG_DEBUG(Render_Vulkan, "Processing ID: {:016X} (type {})", curr_header.Id(),
                  curr_header.Type());

        if (curr_header.Type() == CacheEntryType::FS_CONFIG) {
            pending_configs.push_back({curr_header.Id(), curr_offset});
        } else if (curr_header.Type() == CacheEntryType::FS_SPIRV) {

            // Only use SPIRV entries if we are not regenerating the cache, as the driver or
            // user settings do not match, which could lead to different SPIRV.
            // These will be regenerated from the cached config later.
            if (!regenerate_file) {
                LOG_DEBUG(Render_Vulkan, "    processing SPIRV.");

                curr = fs_cache.ReadAt(curr_offset);
                if (!curr.Valid() || curr.Type() != CacheEntryType::FS_SPIRV) {
                    MALFORMED_DISK_CACHE;
                }

                const auto data_span = curr.Data();
                if (!data_span.empty() && fragment_shaders.find(curr.Id()) == fragment_shaders.end()) {
                    SpirvLoadJob job;
                    job.id = curr.Id();
                    job.bytes.assign(data_span.begin(), data_span.end());
                    spirv_jobs.push_back(std::move(job));
                }
            } else {
                report_progress();
            }
        } else {
            MALFORMED_DISK_CACHE;
        }
    }

    if (!spirv_jobs.empty()) {
        for (auto& job : spirv_jobs) {
            parent.shader_workers.QueueWork([this, &job, &stop_loading, &report_progress] {
                if (!stop_loading && job.bytes.size() >= sizeof(u32)) {
                    const auto spirv = std::span<const u32>(
                        reinterpret_cast<const u32*>(job.bytes.data()),
                        job.bytes.size() / sizeof(u32));
                    job.module = CompileSPV(spirv, parent.instance.GetDevice());
                }
                report_progress();
            });
        }
        parent.shader_workers.WaitForRequests();
        if (stop_loading) {
            for (auto& job : spirv_jobs) {
                if (job.module) {
                    parent.instance.GetDevice().destroyShaderModule(job.module);
                }
            }
            cleanup_on_error();
            return true;
        }
        for (auto& job : spirv_jobs) {
            if (!job.module) {
                LOG_ERROR(Render_Vulkan, "Unexpected program compilation failure");
                continue;
            }
            auto [iter_spirv, new_program] =
                fragment_shaders.try_emplace(job.id, parent.instance);
            if (new_program) {
                iter_spirv->second.module = job.module;
                iter_spirv->second.MarkDone();
            } else {
                parent.instance.GetDevice().destroyShaderModule(job.module);
            }
        }
    }

    // Once we have all the shader instances created from SPIRV, link or parallel-regenerate configs.
    LOG_DEBUG(Render_Vulkan, "Linking with config entries.");

    struct RegenFSJob {
        u64 hash{};
        FSConfigEntry entry;
        std::vector<u32> spirv;
        vk::ShaderModule module{};
    };
    std::vector<RegenFSJob> regen_jobs;

    for (auto& offset : pending_configs) {
        if (stop_loading) {
            cleanup_on_error();
            return true;
        }

        LOG_DEBUG(Render_Vulkan, "Linking {:016X}.", offset.first);

        if (fragment_shaders.find(offset.first) != fragment_shaders.end()) {
            // SPIRV of config was already compiled, no need to regenerate
            // it from the cache. This can only happen if we are not regenerating
            // the cache.
            report_progress();
            LOG_DEBUG(Render_Vulkan, "    linked with existing SPIRV.");
            continue;
        }

        curr = fs_cache.ReadAt(offset.second);
        const FSConfigEntry* entry;

        if (!curr.Valid() || curr.Type() != CacheEntryType::FS_CONFIG ||
            !(entry = curr.Payload<FSConfigEntry>()) ||
            entry->version != FSConfigEntry::EXPECTED_VERSION) {
            MALFORMED_DISK_CACHE;
        }

        const auto fs_config_hash = entry->fs_config.Hash();
        if (curr.Id() != fs_config_hash) {
            LOG_ERROR(Render_Vulkan, "Unexpected FSConfig hash mismatch");
            report_progress();
            continue;
        }

        regen_jobs.push_back(RegenFSJob{
            .hash = fs_config_hash,
            .entry = *entry,
        });
    }

    if (!regen_jobs.empty()) {
        for (auto& job : regen_jobs) {
            parent.shader_workers.QueueWork([this, &job, &stop_loading, &report_progress] {
                if (!stop_loading) {
                    if (parent.profile.vk_use_spirv_generator &&
                        !job.entry.fs_config.UsesSpirvIncompatibleConfig()) {
                        job.spirv = SPIRV::GenerateFragmentShader(job.entry.fs_config, parent.profile);
                        job.module = CompileSPV(job.spirv, parent.instance.GetDevice());
                    } else {
                        UserConfig user{};
                        const std::string code_glsl =
                            GLSL::GenerateFragmentShader(job.entry.fs_config, user, parent.profile);
                        if (!code_glsl.empty()) {
                            job.spirv = CompileGLSL(code_glsl, vk::ShaderStageFlagBits::eFragment);
                            job.module = CompileSPV(job.spirv, parent.instance.GetDevice());
                        } else {
                            LOG_ERROR(Render_Vulkan, "Failed to retrieve fragment shader");
                        }
                    }
                }
                report_progress();
            });
        }
        parent.shader_workers.WaitForRequests();
        if (stop_loading) {
            for (auto& job : regen_jobs) {
                if (job.module) {
                    parent.instance.GetDevice().destroyShaderModule(job.module);
                }
            }
            cleanup_on_error();
            return true;
        }
        for (auto& job : regen_jobs) {
            if (!job.module) {
                continue;
            }
            const auto [it, new_shader] =
                fragment_shaders.try_emplace(job.hash, parent.instance);
            if (new_shader) {
                it->second.module = job.module;
                it->second.MarkDone();
                if (regenerate_file) {
                    AppendFSSPIRV(*regenerate_file, job.spirv, job.hash);
                    AppendFSConfig(*regenerate_file, job.entry, job.hash);
                }
            } else {
                parent.instance.GetDevice().destroyShaderModule(job.module);
            }
            LOG_DEBUG(Render_Vulkan, "    linked with new SPIRV.");
        }
    }

    if (regenerate_file) {
        // If we are regenerating, replace the old file with the new one.
        fs_cache.SwitchMode(CacheFile::CacheOpMode::DELETE);
        regenerate_file.reset();
        FileUtil::Rename(GetFSFile(title_id, true), GetFSFile(title_id, false));
    }

    // Switch to append mode to receive new entries.
    return fs_cache.SwitchMode(CacheFile::CacheOpMode::APPEND);
}

bool ShaderDiskCache::InitGSCache(const std::atomic_bool& stop_loading,
                                  const VideoCore::DiskResourceLoadCallback& callback) {
    std::vector<std::pair<u64, size_t>> pending_configs;
    std::unique_ptr<CacheFile> regenerate_file;

    auto cleanup_on_error = [&]() {
        fixed_geometry_shaders.clear();
        if (regenerate_file) {
            regenerate_file->SwitchMode(CacheFile::CacheOpMode::DELETE);
        }
    };

    LOG_INFO(Render_Vulkan, "Loading GS disk shader cache for title {:016X}", title_id);

    gs_cache.SetFilePath(GetGSFile(title_id, false));

    if (!gs_cache.SwitchMode(CacheFile::CacheOpMode::READ)) {
        LOG_INFO(Render_Vulkan, "Missing GS disk shader cache for title {:016X}", title_id);
        cleanup_on_error();
        return false;
    }

    u32 tot_entries = gs_cache.GetTotalEntries();
    auto curr = gs_cache.ReadFirst();
    if (!curr.Valid() || curr.Type() != CacheEntryType::FILE_INFO) {
        MALFORMED_DISK_CACHE;
    }

    const FileInfoEntry* file_info = curr.Payload<FileInfoEntry>();
    if (!file_info || file_info->cache_magic != FileInfoEntry::CACHE_FILE_MAGIC ||
        file_info->file_version != FileInfoEntry::CACHE_FILE_VERSION ||
        file_info->file_type != CacheFileType::GS_CACHE) {
        MALFORMED_DISK_CACHE;
    }

    if (file_info->config_struct_hash != PicaGSConfigState::StructHash()) {
        LOG_ERROR(Render_Vulkan,
                  "Cache was created for a different PicaGSConfigState, resetting...");
        cleanup_on_error();
        return false;
    }

    // There is no need to load geometry shaders if we don't support them.
    // We can just load the known IDs and skip SPIRV and cache regeneration.
    const auto geo_shaders_needed = parent.instance.UseGeometryShaders() &&
                                    !parent.instance.IsFragmentShaderBarycentricSupported();

    if (geo_shaders_needed && file_info->source_hash != GetSourceFileCacheVersionHash()) {
        LOG_INFO(Render_Vulkan, "Cache contains old fragment program, cache needs regeneration.");
        regenerate_file = std::make_unique<CacheFile>(GetGSFile(title_id, true));
    }

    if (geo_shaders_needed && file_info->profile != parent.profile && !regenerate_file) {
        LOG_INFO(Render_Vulkan,
                 "Cache has driver and user settings mismatch, cache needs regeneration.");
        regenerate_file = std::make_unique<CacheFile>(GetGSFile(title_id, true));
    }

    if (regenerate_file) {
        RecreateCache(*regenerate_file, CacheFileType::GS_CACHE);
    }

    CacheEntry::CacheEntryHeader curr_header = curr.Header();
    size_t curr_offset = curr.Position();

    size_t tot_callback_index = tot_entries > 0 ? (tot_entries - 1) : 0;
    std::atomic<size_t> current_callback_index{0};
    std::mutex callback_mutex;
    const auto report_progress = [&](std::size_t inc = 1) {
        const size_t idx = current_callback_index.fetch_add(inc, std::memory_order_relaxed);
        if (callback) {
            std::scoped_lock lock(callback_mutex);
            callback(VideoCore::LoadCallbackStage::Build, idx, tot_callback_index,
                     "Geometry Shader");
        }
    };

    struct SpirvLoadJob {
        u64 id{};
        std::vector<u8> bytes;
        vk::ShaderModule module{};
    };
    std::vector<SpirvLoadJob> spirv_jobs;

    // Scan the entire file first, while keeping track of configs.
    // SPIRV entries are compiled in parallel on shader_workers.
    for (int i = 1; i < tot_entries; i++) {
        if (stop_loading) {
            cleanup_on_error();
            return true;
        }

        std::tie(curr_offset, curr_header) = gs_cache.ReadNextHeader(curr_header, curr_offset);

        if (!curr_header.Valid()) {
            MALFORMED_DISK_CACHE;
        }

        LOG_DEBUG(Render_Vulkan, "Processing ID: {:016X} (type {})", curr_header.Id(),
                  curr_header.Type());

        if (curr_header.Type() == CacheEntryType::GS_CONFIG) {
            if (geo_shaders_needed) {
                pending_configs.push_back({curr_header.Id(), curr_offset});
            } else {
                known_geometry_shaders.emplace(curr_header.Id());
                report_progress();
            }
        } else if (curr_header.Type() == CacheEntryType::GS_SPIRV) {

            // Only use SPIRV entries if we are not regenerating the cache, as the driver or
            // user settings do not match, which could lead to different SPIRV.
            // These will be regenerated from the cached config later.
            // Also, only use SPIRV entries if we support geometry shaders on this device.
            if (geo_shaders_needed && !regenerate_file) {
                LOG_DEBUG(Render_Vulkan, "    processing SPIRV.");

                curr = gs_cache.ReadAt(curr_offset);
                if (!curr.Valid() || curr.Type() != CacheEntryType::GS_SPIRV) {
                    MALFORMED_DISK_CACHE;
                }

                const auto data_span = curr.Data();
                if (!data_span.empty() &&
                    fixed_geometry_shaders.find(curr.Id()) == fixed_geometry_shaders.end()) {
                    SpirvLoadJob job;
                    job.id = curr.Id();
                    job.bytes.assign(data_span.begin(), data_span.end());
                    spirv_jobs.push_back(std::move(job));
                }
            } else {
                report_progress();
            }
        } else {
            MALFORMED_DISK_CACHE;
        }
    }

    if (!spirv_jobs.empty()) {
        for (auto& job : spirv_jobs) {
            parent.shader_workers.QueueWork([this, &job, &stop_loading, &report_progress] {
                if (!stop_loading && job.bytes.size() >= sizeof(u32)) {
                    const auto spirv = std::span<const u32>(
                        reinterpret_cast<const u32*>(job.bytes.data()),
                        job.bytes.size() / sizeof(u32));
                    job.module = CompileSPV(spirv, parent.instance.GetDevice());
                }
                report_progress();
            });
        }
        parent.shader_workers.WaitForRequests();
        if (stop_loading) {
            for (auto& job : spirv_jobs) {
                if (job.module) {
                    parent.instance.GetDevice().destroyShaderModule(job.module);
                }
            }
            cleanup_on_error();
            return true;
        }
        for (auto& job : spirv_jobs) {
            if (!job.module) {
                LOG_ERROR(Render_Vulkan, "Unexpected program compilation failure");
                continue;
            }
            auto [iter_spirv, new_program] =
                fixed_geometry_shaders.try_emplace(job.id, parent.instance);
            if (new_program) {
                iter_spirv->second.module = job.module;
                iter_spirv->second.MarkDone();
            } else {
                parent.instance.GetDevice().destroyShaderModule(job.module);
            }
        }
    }

    // Once we have all the shader instances created from SPIRV, we can link them to the GS configs.
    LOG_DEBUG(Render_Vulkan, "Linking with config entries.");

    for (auto& offset : pending_configs) {
        if (stop_loading) {
            cleanup_on_error();
            return true;
        }

        report_progress();

        LOG_DEBUG(Render_Vulkan, "Linking {:016X}.", offset.first);

        if (fixed_geometry_shaders.find(offset.first) != fixed_geometry_shaders.end()) {
            // SPIRV of config was already compiled, no need to regenerate
            // it from the cache. This can only happen if we are not regenerating
            // the cache.
            LOG_DEBUG(Render_Vulkan, "    linked with existing SPIRV.");
            continue;
        }

        // Cached SPIRV not found, need to recompile. Should only happen if
        // we are regenerating the cache.

        curr = gs_cache.ReadAt(offset.second);
        const GSConfigEntry* entry;

        if (!curr.Valid() || curr.Type() != CacheEntryType::GS_CONFIG ||
            !(entry = curr.Payload<GSConfigEntry>()) ||
            entry->version != GSConfigEntry::EXPECTED_VERSION) {
            MALFORMED_DISK_CACHE;
        }

        const auto gs_config_hash = entry->gs_config.Hash();
        if (curr.Id() != gs_config_hash) {
            LOG_ERROR(Render_Vulkan, "Unexpected PicaGSConfigState hash mismatch");
            continue;
        }

        const auto [it, new_shader] =
            fixed_geometry_shaders.try_emplace(gs_config_hash, parent.instance);
        auto& shader = it->second;

        std::vector<u32> spirv;
        ExtraFixedGSConfig extra;
        extra.use_clip_planes = parent.profile.has_clip_planes;
        extra.separable_shader = true;

        const auto code_glsl = GLSL::GenerateFixedGeometryShader(entry->gs_config, extra);

        if (code_glsl.empty()) {
            LOG_ERROR(Render_Vulkan, "Failed to retrieve fixed geometry shader");
            fixed_geometry_shaders.erase(it);
            continue;
        }

        spirv = CompileGLSL(code_glsl, vk::ShaderStageFlagBits::eGeometry);
        shader.module = CompileSPV(spirv, parent.instance.GetDevice());
        shader.MarkDone();

        if (regenerate_file) {
            // Append the config and SPIRV to the new file.
            AppendGSSPIRV(*regenerate_file, spirv, gs_config_hash);
            AppendGSConfig(*regenerate_file, *entry, gs_config_hash);
        }

        LOG_DEBUG(Render_Vulkan, "    linked with new SPIRV.");
    }

    if (regenerate_file) {
        // If we are regenerating, replace the old file with the new one.
        gs_cache.SwitchMode(CacheFile::CacheOpMode::DELETE);
        regenerate_file.reset();
        FileUtil::Rename(GetGSFile(title_id, true), GetGSFile(title_id, false));
    }

    // Switch to append mode to receive new entries.
    return gs_cache.SwitchMode(CacheFile::CacheOpMode::APPEND);
}

bool ShaderDiskCache::InitPLCache(const std::atomic_bool& stop_loading,
                                  const VideoCore::DiskResourceLoadCallback& callback) {

    auto cleanup_on_error = [&]() {
        graphics_pipelines.clear();
        loaded_cached_pipelines.clear();
    };

    LOG_INFO(Render_Vulkan, "Loading PL disk shader cache for title {:016X}", title_id);

    pl_cache.SetFilePath(GetPLFile(title_id, false));

    if (!pl_cache.SwitchMode(CacheFile::CacheOpMode::READ)) {
        LOG_INFO(Render_Vulkan, "Missing PL disk shader cache for title {:016X}", title_id);
        cleanup_on_error();
        return false;
    }

    u32 tot_entries = pl_cache.GetTotalEntries();
    auto curr = pl_cache.ReadFirst();
    if (!curr.Valid() || curr.Type() != CacheEntryType::FILE_INFO) {
        MALFORMED_DISK_CACHE;
    }

    const FileInfoEntry* file_info = curr.Payload<FileInfoEntry>();
    if (!file_info || file_info->cache_magic != FileInfoEntry::CACHE_FILE_MAGIC ||
        file_info->file_version != FileInfoEntry::CACHE_FILE_VERSION ||
        file_info->file_type != CacheFileType::PL_CACHE) {
        MALFORMED_DISK_CACHE;
    }

    if (file_info->config_struct_hash != StaticPipelineInfo::StructHash()) {
        LOG_ERROR(Render_Vulkan,
                  "Cache was created for a different StaticPipelineInfo, resetting...");
        cleanup_on_error();
        return false;
    }

    size_t current_callback_index = 0;
    size_t tot_callback_index = tot_entries - 1;

    // There is only one entry type in the pipeline info cache,
    // no need to keep track of anything.
    for (int i = 1; i < tot_entries; i++) {
        if (stop_loading) {
            cleanup_on_error();
            return true;
        }

        curr = pl_cache.ReadNext(curr);

        if (!curr.Valid()) {
            MALFORMED_DISK_CACHE;
        }

        LOG_DEBUG(Render_Vulkan, "Processing ID: {:016X} (type {})", curr.Id(), curr.Type());

        if (curr.Type() == CacheEntryType::PL_CONFIG) {

            const PLConfigEntry* entry;

            if (!(entry = curr.Payload<PLConfigEntry>()) ||
                entry->version != PLConfigEntry::EXPECTED_VERSION) {
                MALFORMED_DISK_CACHE;
            }

            if (callback) {
                callback(VideoCore::LoadCallbackStage::Prepare, current_callback_index++,
                         tot_callback_index, "Pipeline");
            }

            known_graphic_pipelines.emplace(curr.Id());
            auto pl_hash_opt = entry->pl_info.OptimizedHash(parent.instance);

            if (graphics_pipelines.find(pl_hash_opt) != graphics_pipelines.end()) {
                // Multiple entries can have the same optimized hash. Skip if that's the case.
                LOG_DEBUG(Render_Vulkan, "    skipping.", curr.Id());
                continue;
            }

            // Fetch all the shaders used in the pipeline,
            // if any is missing we cannot build it.
            std::array<Shader*, MAX_SHADER_STAGES> shaders;

            LOG_DEBUG(Render_Vulkan, "    uses VS: {:016X}, FS: {:016X}, GS: {:016X}",
                      entry->pl_info.shader_ids[ProgramType::VS],
                      entry->pl_info.shader_ids[ProgramType::FS],
                      entry->pl_info.shader_ids[ProgramType::GS]);

            if (entry->pl_info.shader_ids[ProgramType::VS]) {
                auto it_vs =
                    programmable_vertex_map.find(entry->pl_info.shader_ids[ProgramType::VS]);
                if (it_vs == programmable_vertex_map.end()) {
                    LOG_ERROR(Render_Vulkan, "Missing vertex shader {:016X} for pipeline {:016X}",
                              entry->pl_info.shader_ids[ProgramType::VS], curr.Id());
                    continue;
                }
                shaders[ProgramType::VS] = it_vs->second;
            } else {
                shaders[ProgramType::VS] = &parent.trivial_vertex_shader;
            }

            auto it_fs = fragment_shaders.find(entry->pl_info.shader_ids[ProgramType::FS]);
            if (it_fs == fragment_shaders.end()) {
                LOG_ERROR(Render_Vulkan, "Missing fragment shader {:016X} for pipeline {:016X}",
                          entry->pl_info.shader_ids[ProgramType::FS], curr.Id());
                continue;
            }
            shaders[ProgramType::FS] = &it_fs->second;

            if (parent.instance.UseGeometryShaders() &&
                !parent.instance.IsFragmentShaderBarycentricSupported() &&
                entry->pl_info.shader_ids[ProgramType::GS]) {
                auto it_gs =
                    fixed_geometry_shaders.find(entry->pl_info.shader_ids[ProgramType::GS]);
                if (it_gs == fixed_geometry_shaders.end()) {
                    LOG_ERROR(Render_Vulkan, "Missing geometry shader {:016X} for pipeline {:016X}",
                              entry->pl_info.shader_ids[ProgramType::GS], curr.Id());
                    continue;
                }
                shaders[ProgramType::GS] = &it_gs->second;
            } else {
                shaders[ProgramType::GS] = nullptr;
            }

            // Build the pipeline using the cached pipeline info.
            // The dynamic state can be left default initialized.
            PipelineInfo info{};
            info.state = entry->pl_info;

            auto [it_pl, _] = graphics_pipelines.try_emplace(pl_hash_opt);
            it_pl.value() = std::make_unique<GraphicsPipeline>(
                parent.instance, parent.renderpass_cache, info, *parent.driver_pipeline_cache,
                *parent.pipeline_layout, shaders, &parent.pipeline_workers,
                &parent.pipelines_built_since_save);

            // The cached shaders are compiled above, so a pipeline that is not built yet was queued
            if (!it_pl.value()->TryBuild(false)) {
                loaded_cached_pipelines.push_back(it_pl.value().get());
            }

            LOG_DEBUG(Render_Vulkan, "    built.");

        } else {
            MALFORMED_DISK_CACHE;
        }
    }

    // Switch to append mode to receive new entries.
    return pl_cache.SwitchMode(CacheFile::CacheOpMode::APPEND);
}

void ShaderDiskCache::AppendVSConfigProgram(CacheFile& file,
                                            const Pica::Shader::Generator::PicaVSConfig& config,
                                            const Pica::ShaderSetup& setup, u64 config_id,
                                            u64 spirv_id) {

    VSConfigEntry entry;
    entry.version = VSConfigEntry::EXPECTED_VERSION;
    entry.vs_config = config;
    entry.spirv_entry_id = spirv_id;
    entry.program_entry_id =
        Common::HashCombine(config.state.program_hash, config.state.swizzle_hash);

    bool new_entry = known_vertex_programs.emplace(entry.program_entry_id).second;
    if (new_entry) {
        std::unique_ptr<VSProgramEntry> prog_entry = std::make_unique<VSProgramEntry>();
        prog_entry->version = VSProgramEntry::EXPECTED_VERSION;
        prog_entry->program_len = setup.GetBiggestProgramSize();
        prog_entry->program_code = setup.GetProgramCode();
        prog_entry->swizzle_len = setup.GetBiggestSwizzleSize();
        prog_entry->swizzle_code = setup.GetSwizzleData();

        AppendVSProgram(file, *prog_entry, entry.program_entry_id);
    }

    AppendVSConfig(file, entry, config_id);
}

void ShaderDiskCache::AppendVSProgram(CacheFile& file, const VSProgramEntry& entry,
                                      u64 program_id) {
    file.Append(CacheEntryType::VS_PROGRAM, program_id, entry, true);
}

void ShaderDiskCache::AppendVSConfig(CacheFile& file, const VSConfigEntry& entry, u64 config_id) {
    file.Append(CacheEntryType::VS_CONFIG, config_id, entry, true);
}

void ShaderDiskCache::AppendVSSPIRV(CacheFile& file, std::span<const u32> program, u64 program_id) {
    file.Append(CacheEntryType::VS_SPIRV, program_id,
                {reinterpret_cast<const u8*>(program.data()), program.size() * sizeof(u32)}, true);
}

void ShaderDiskCache::AppendFSConfig(CacheFile& file, const FSConfigEntry& entry, u64 config_id) {
    file.Append(CacheEntryType::FS_CONFIG, config_id, entry, true);
}

void ShaderDiskCache::AppendFSSPIRV(CacheFile& file, std::span<const u32> program, u64 program_id) {
    file.Append(CacheEntryType::FS_SPIRV, program_id,
                {reinterpret_cast<const u8*>(program.data()), program.size() * sizeof(u32)}, true);
}

void ShaderDiskCache::AppendGSConfig(CacheFile& file, const GSConfigEntry& entry, u64 config_id) {
    file.Append(CacheEntryType::GS_CONFIG, config_id, entry, true);
}

void ShaderDiskCache::AppendGSSPIRV(CacheFile& file, std::span<const u32> program, u64 program_id) {
    file.Append(CacheEntryType::GS_SPIRV, program_id,
                {reinterpret_cast<const u8*>(program.data()), program.size() * sizeof(u32)}, true);
}

void ShaderDiskCache::AppendPLConfig(CacheFile& file, const PLConfigEntry& entry, u64 config_id) {
    file.Append(CacheEntryType::PL_CONFIG, config_id, entry, true);
}

namespace {

struct RomVSDoneMarker {
    u32 magic = 0x52565331; // "RVS1"
    std::array<u8, 64> source_hash{};
    u64 profile_hash{};
};
static_assert(std::is_trivially_copyable_v<RomVSDoneMarker>);

struct LocalRomFSDirMeta {
    u32_le parent_directory_offset;
    u32_le next_sibling_offset;
    u32_le first_child_directory_offset;
    u32_le first_file_offset;
    u32_le hash_bucket_next;
    u32_le name_length;
};
static_assert(sizeof(LocalRomFSDirMeta) == 0x18);

struct LocalRomFSFileMeta {
    u32_le parent_directory_offset;
    u32_le next_sibling_offset;
    u64_le file_data_offset;
    u64_le file_data_length;
    u32_le hash_bucket_next;
    u32_le name_length;
};
static_assert(sizeof(LocalRomFSFileMeta) == 0x20);

std::string LowerAsciiExtFromUtf16(std::span<const u8> utf16le) {
    std::string name;
    name.reserve(utf16le.size() / 2);
    for (size_t i = 0; i + 1 < utf16le.size(); i += 2) {
        const u16 ch = static_cast<u16>(utf16le[i]) | (static_cast<u16>(utf16le[i + 1]) << 8);
        name.push_back(ch < 128 ? static_cast<char>(std::tolower(static_cast<unsigned char>(ch)))
                                : '?');
    }
    const size_t dot = name.find_last_of('.');
    return dot == std::string::npos ? std::string{} : name.substr(dot);
}

bool ContainsShaderWordUtf16(std::span<const u8> utf16le) {
    std::string name;
    name.reserve(utf16le.size() / 2);
    for (size_t i = 0; i + 1 < utf16le.size(); i += 2) {
        const u16 ch = static_cast<u16>(utf16le[i]) | (static_cast<u16>(utf16le[i + 1]) << 8);
        name.push_back(ch < 128 ? static_cast<char>(std::tolower(static_cast<unsigned char>(ch)))
                                : '?');
    }
    return name.find("shader") != std::string::npos || name.find("shbin") != std::string::npos;
}

template <typename T>
bool ReadStructFromBytes(std::span<const u8> buf, size_t offset, T& out) {
    if (offset > buf.size() || sizeof(T) > buf.size() - offset) {
        return false;
    }
    std::memcpy(&out, buf.data() + offset, sizeof(T));
    return true;
}

struct PrecompileVSJob {
    u64 spirv_id{};
    Common::HashableString<> glsl;
    std::vector<u32> spirv;
    vk::ShaderModule module{};
};

void CollectDVLBFromBuffer(std::span<const u8> buf, const Pica::Shader::Profile& profile,
                           std::unordered_set<u64>& seen_spirv_ids,
                           const std::unordered_map<u64, Shader>& existing_cache,
                           std::vector<PrecompileVSJob>& out_jobs) {
    using nihstro::DVLBHeader;
    using nihstro::DVLEHeader;
    using nihstro::DVLPHeader;
    using OutputAttr = Pica::RasterizerRegs::VSOutputAttributes;

    constexpr size_t MIN_DVLB_SIZE = sizeof(DVLBHeader) + sizeof(u32) + sizeof(DVLPHeader) + sizeof(DVLEHeader);
    if (buf.size() < MIN_DVLB_SIZE) {
        return;
    }

    auto setup = std::make_unique<Pica::ShaderSetup>();
    const size_t limit = buf.size() - MIN_DVLB_SIZE;
    for (size_t pos = 0; pos <= limit; pos += 4) {
        u32 magic = 0;
        std::memcpy(&magic, buf.data() + pos, sizeof(magic));
        if (magic != DVLBHeader::MAGIC_WORD) {
            continue;
        }

        DVLBHeader dvlb{};
        if (!ReadStructFromBytes(buf, pos, dvlb)) {
            continue;
        }
        if (dvlb.num_programs == 0 || dvlb.num_programs > 32) {
            continue;
        }
        const size_t dvle_table_bytes = static_cast<size_t>(dvlb.num_programs) * sizeof(u32);
        if (sizeof(DVLBHeader) + dvle_table_bytes > buf.size() - pos) {
            continue;
        }

        const size_t dvlp_pos = pos + sizeof(DVLBHeader) + dvle_table_bytes;
        DVLPHeader dvlp{};
        if (!ReadStructFromBytes(buf, dvlp_pos, dvlp) || dvlp.magic_word != DVLPHeader::MAGIC_WORD) {
            continue;
        }
        if (dvlp.binary_size_words == 0 || dvlp.binary_size_words > Pica::MAX_PROGRAM_CODE_LENGTH ||
            dvlp.swizzle_info_num_entries > Pica::MAX_SWIZZLE_DATA_LENGTH) {
            continue;
        }

        const size_t code_bytes = static_cast<size_t>(dvlp.binary_size_words) * sizeof(u32);
        if (dvlp.binary_offset > buf.size() - dvlp_pos ||
            code_bytes > buf.size() - dvlp_pos - dvlp.binary_offset) {
            continue;
        }
        const size_t swizzle_bytes =
            static_cast<size_t>(dvlp.swizzle_info_num_entries) * 2 * sizeof(u32);
        if (dvlp.swizzle_info_offset > buf.size() - dvlp_pos ||
            swizzle_bytes > buf.size() - dvlp_pos - dvlp.swizzle_info_offset) {
            continue;
        }

        Pica::ProgramCode program_code{};
        std::memcpy(program_code.data(), buf.data() + dvlp_pos + dvlp.binary_offset, code_bytes);

        Pica::SwizzleData swizzle_data{};
        const u8* swz_ptr = buf.data() + dvlp_pos + dvlp.swizzle_info_offset;
        for (u32 s = 0; s < dvlp.swizzle_info_num_entries; ++s) {
            u32 pattern = 0;
            std::memcpy(&pattern, swz_ptr + static_cast<size_t>(s) * 8, sizeof(u32));
            swizzle_data[s] = pattern;
        }

        setup->UpdateProgramCode(program_code, dvlp.binary_size_words);
        setup->UpdateSwizzleData(swizzle_data, dvlp.swizzle_info_num_entries);
        setup->DoProgramCodeFixup();

        bool any_valid_dvle = false;
        size_t max_block_end = dvlp_pos + dvlp.binary_offset + code_bytes;
        for (u32 p = 0; p < dvlb.num_programs; ++p) {
            u32 dvle_rel_off = 0;
            std::memcpy(&dvle_rel_off, buf.data() + pos + sizeof(DVLBHeader) + p * sizeof(u32),
                        sizeof(u32));
            if (dvle_rel_off > buf.size() - pos) {
                continue;
            }
            const size_t dvle_pos = pos + dvle_rel_off;
            DVLEHeader dvle{};
            if (!ReadStructFromBytes(buf, dvle_pos, dvle) ||
                dvle.magic_word != DVLEHeader::MAGIC_WORD) {
                continue;
            }
            max_block_end = std::max(max_block_end, dvle_pos + sizeof(DVLEHeader));
            if (dvle.type != DVLEHeader::ShaderType::VERTEX ||
                dvle.main_offset_words >= dvlp.binary_size_words ||
                dvle.output_register_table_size > 32) {
                continue;
            }
            if (dvle.output_register_table_offset > buf.size() - dvle_pos) {
                continue;
            }
            const size_t out_table_bytes = static_cast<size_t>(dvle.output_register_table_size) * 8;
            if (out_table_bytes > buf.size() - dvle_pos - dvle.output_register_table_offset) {
                continue;
            }

            any_valid_dvle = true;

            std::array<OutputAttr, 7> raw_outputs{};
            for (auto& attr : raw_outputs) {
                attr.map_x.Assign(OutputAttr::INVALID);
                attr.map_y.Assign(OutputAttr::INVALID);
                attr.map_z.Assign(OutputAttr::INVALID);
                attr.map_w.Assign(OutputAttr::INVALID);
            }

            u32 output_mask = 0;
            const u8* out_ptr = buf.data() + dvle_pos + dvle.output_register_table_offset;
            for (u32 o = 0; o < dvle.output_register_table_size; ++o) {
                u64 hex = 0;
                std::memcpy(&hex, out_ptr + static_cast<size_t>(o) * 8, sizeof(u64));
                const u16 type = static_cast<u16>(hex & 0xFFFFu);
                const u16 id = static_cast<u16>((hex >> 16) & 0xFFFFu);
                const u8 mask = static_cast<u8>((hex >> 32) & 0xFu);
                if (id >= 7) {
                    continue;
                }

                OutputAttr::Semantic sems[4] = {OutputAttr::INVALID, OutputAttr::INVALID,
                                                OutputAttr::INVALID, OutputAttr::INVALID};
                switch (type) {
                case 0: // POSITION
                    sems[0] = OutputAttr::POSITION_X;
                    sems[1] = OutputAttr::POSITION_Y;
                    sems[2] = OutputAttr::POSITION_Z;
                    sems[3] = OutputAttr::POSITION_W;
                    break;
                case 1: // QUATERNION
                    sems[0] = OutputAttr::QUATERNION_X;
                    sems[1] = OutputAttr::QUATERNION_Y;
                    sems[2] = OutputAttr::QUATERNION_Z;
                    sems[3] = OutputAttr::QUATERNION_W;
                    break;
                case 2: // COLOR
                    sems[0] = OutputAttr::COLOR_R;
                    sems[1] = OutputAttr::COLOR_G;
                    sems[2] = OutputAttr::COLOR_B;
                    sems[3] = OutputAttr::COLOR_A;
                    break;
                case 3: // TEXCOORD0
                    sems[0] = OutputAttr::TEXCOORD0_U;
                    sems[1] = OutputAttr::TEXCOORD0_V;
                    break;
                case 4: // TEXCOORD0_W
                    sems[0] = OutputAttr::TEXCOORD0_W;
                    break;
                case 5: // TEXCOORD1
                    sems[0] = OutputAttr::TEXCOORD1_U;
                    sems[1] = OutputAttr::TEXCOORD1_V;
                    break;
                case 6: // TEXCOORD2
                    sems[0] = OutputAttr::TEXCOORD2_U;
                    sems[1] = OutputAttr::TEXCOORD2_V;
                    break;
                case 8: // VIEW
                    sems[0] = OutputAttr::VIEW_X;
                    sems[1] = OutputAttr::VIEW_Y;
                    sems[2] = OutputAttr::VIEW_Z;
                    break;
                default:
                    continue;
                }

                output_mask |= (1u << id);
                if ((mask & 1u) && sems[0] != OutputAttr::INVALID)
                    raw_outputs[id].map_x.Assign(sems[0]);
                if ((mask & 2u) && sems[1] != OutputAttr::INVALID)
                    raw_outputs[id].map_y.Assign(sems[1]);
                if ((mask & 4u) && sems[2] != OutputAttr::INVALID)
                    raw_outputs[id].map_z.Assign(sems[2]);
                if ((mask & 8u) && sems[3] != OutputAttr::INVALID)
                    raw_outputs[id].map_w.Assign(sems[3]);
            }

            if (output_mask == 0) {
                output_mask = 1u;
                raw_outputs[0].map_x.Assign(OutputAttr::POSITION_X);
                raw_outputs[0].map_y.Assign(OutputAttr::POSITION_Y);
                raw_outputs[0].map_z.Assign(OutputAttr::POSITION_Z);
                raw_outputs[0].map_w.Assign(OutputAttr::POSITION_W);
            }

            Pica::RegsInternal dummy_regs{};
            dummy_regs.vs.main_offset.Assign(dvle.main_offset_words);
            dummy_regs.vs.output_mask.Assign(output_mask);
            dummy_regs.lighting.disable.Assign(1);

            // Count packed outputs and map hardware output registers into packed gs_state slots
            u32 packed_total = 0;
            std::array<OutputAttr, 7> packed_outputs{};
            for (u32 reg = 0; reg < 7; ++reg) {
                if (output_mask & (1u << reg)) {
                    packed_outputs[packed_total++] = raw_outputs[reg];
                }
            }
            dummy_regs.rasterizer.vs_output_total.Assign(packed_total);
            for (u32 s = 0; s < packed_total; ++s) {
                dummy_regs.rasterizer.vs_output_attributes[s] = packed_outputs[s];
            }

            const std::array<bool, 2> gs_modes = {
                false,
                profile.has_geometry_shader && !profile.has_fragment_shader_barycentric,
            };
            for (const bool use_gs : gs_modes) {
                if (use_gs && !gs_modes[1]) {
                    continue;
                }
                dummy_regs.lighting.disable.Assign(use_gs ? 0 : 1);
                PicaVSConfig config{dummy_regs, *setup};

                ExtraVSConfig extra{};
                extra.use_clip_planes = profile.has_clip_planes;
                extra.use_geometry_shader = use_gs;
                extra.sanitize_mul = profile.enable_accurate_mul;
                extra.separable_shader = profile.has_separable_shaders;
                extra.load_flags.fill(AttribLoadFlags::Float);

                auto glsl = Common::HashableString<>(
                    GLSL::GenerateVertexShader(*setup, config, extra));
                if (glsl.empty()) {
                    continue;
                }
                const u64 spirv_id = glsl.Hash();
                if (!seen_spirv_ids.insert(spirv_id).second ||
                    existing_cache.find(spirv_id) != existing_cache.end()) {
                    continue;
                }
                out_jobs.push_back(PrecompileVSJob{
                    .spirv_id = spirv_id,
                    .glsl = std::move(glsl),
                });
            }
        }

        if (any_valid_dvle && max_block_end > pos + 4) {
            const size_t aligned_next = Common::AlignDown(max_block_end - 1, size_t{4});
            if (aligned_next > pos) {
                pos = aligned_next;
            }
        }
    }
}

VertexLayout MakeCommonSoftwareLayout() {
    constexpr std::array sizes = {4, 4, 2, 2, 2, 1, 4, 3};
    VertexLayout layout{
        .binding_count = 1,
        .attribute_count = 8,
    };
    layout.bindings[0].binding.Assign(0);
    layout.bindings[0].fixed.Assign(0);
    layout.bindings[0].byte_count.Assign(22 * sizeof(float));

    u32 offset = 0;
    for (u32 i = 0; i < 8; ++i) {
        auto& attr = layout.attributes[i];
        attr.binding.Assign(0);
        attr.location.Assign(i);
        attr.offset.Assign(offset);
        attr.type.Assign(Pica::PipelineRegs::VertexAttributeFormat::FLOAT);
        attr.size.Assign(sizes[i]);
        offset += sizes[i] * sizeof(float);
    }
    return layout;
}

} // namespace

void ShaderDiskCache::PrecompileRomShaders(const std::atomic_bool& stop_loading,
                                           const VideoCore::DiskResourceLoadCallback& callback) {
    if (!Settings::values.use_disk_shader_cache || title_id == 0 || stop_loading) {
        return;
    }

    const RomVSDoneMarker expected_marker{
        .magic = 0x52565331,
        .source_hash = GetSourceFileCacheVersionHash(),
        .profile_hash = Common::ComputeStructHash64(parent.profile),
    };
    const std::string marker_path = GetRomVSDoneFile(title_id);
    if (FileUtil::Exists(marker_path)) {
        FileUtil::IOFile marker_file{marker_path, "rb"};
        RomVSDoneMarker on_disk{};
        if (marker_file.IsOpen() && marker_file.GetSize() == sizeof(on_disk) &&
            marker_file.ReadBytes(&on_disk, sizeof(on_disk)) == sizeof(on_disk) &&
            std::memcmp(&on_disk, &expected_marker, sizeof(on_disk)) == 0) {
            LOG_INFO(Render_Vulkan,
                     "ROM shader precompile marker up to date for title {:016X}", title_id);
            return;
        }
    }

    const auto start_time = std::chrono::steady_clock::now();
    LOG_INFO(Render_Vulkan, "Scanning title {:016X} for static DVLB shaders...", title_id);

    if (callback) {
        callback(VideoCore::LoadCallbackStage::Prepare, 0, 0, "Preparing shader cache");
    }

    std::unordered_set<u64> seen_spirv_ids;
    std::vector<PrecompileVSJob> jobs;

    auto& loader = Core::System::GetInstance().GetAppLoader();
    std::vector<u8> code_buf;
    if (loader.ReadCode(code_buf) == Loader::ResultStatus::Success && !code_buf.empty()) {
        CollectDVLBFromBuffer(code_buf, parent.profile, seen_spirv_ids, programmable_vertex_cache,
                              jobs);
        code_buf.clear();
        code_buf.shrink_to_fit();
    }

    // Also scan RomFS shader packs/archives within a bounded read & wall-clock budget
    std::shared_ptr<FileSys::RomFSReader> romfs;
    if (!stop_loading && loader.ReadRomFS(romfs) == Loader::ResultStatus::Success && romfs &&
        romfs->GetSize() >= sizeof(FileSys::RomFSHeader)) {
        FileSys::RomFSHeader hdr{};
        if (romfs->ReadFile(0, sizeof(hdr), reinterpret_cast<u8*>(&hdr)) == sizeof(hdr) &&
            hdr.header_length == sizeof(FileSys::RomFSHeader) &&
            hdr.directory_metadata_table.length > 0 &&
            hdr.directory_metadata_table.length <= (32u << 20) &&
            hdr.file_metadata_table.length > 0 &&
            hdr.file_metadata_table.length <= (64u << 20)) {
            std::vector<u8> dir_table(hdr.directory_metadata_table.length);
            std::vector<u8> file_table(hdr.file_metadata_table.length);
            if (romfs->ReadFile(hdr.directory_metadata_table.offset, dir_table.size(),
                                dir_table.data()) == dir_table.size() &&
                romfs->ReadFile(hdr.file_metadata_table.offset, file_table.size(),
                                file_table.data()) == file_table.size()) {
                struct RomFileSpan {
                    int prio;
                    u64 offset;
                    u64 length;
                };
                std::vector<RomFileSpan> candidates;
                std::unordered_set<u32> visited_dirs;
                std::vector<std::pair<u32, bool>> dir_stack{{0u, false}};
                constexpr u32 ROMFS_INVALID = 0xFFFFFFFFu;
                std::size_t walk_guard = 0;

                while (!dir_stack.empty() && !stop_loading && ++walk_guard < 200000) {
                    const auto [dir_off, parent_shader_dir] = dir_stack.back();
                    dir_stack.pop_back();
                    if (dir_off == ROMFS_INVALID || dir_off + sizeof(LocalRomFSDirMeta) > dir_table.size() ||
                        !visited_dirs.insert(dir_off).second) {
                        continue;
                    }
                    LocalRomFSDirMeta dmeta{};
                    std::memcpy(&dmeta, dir_table.data() + dir_off, sizeof(dmeta));
                    bool in_shader_dir = parent_shader_dir;
                    if (dmeta.name_length > 0 &&
                        dir_off + sizeof(dmeta) + dmeta.name_length <= dir_table.size()) {
                        in_shader_dir =
                            in_shader_dir ||
                            ContainsShaderWordUtf16(std::span<const u8>(
                                dir_table.data() + dir_off + sizeof(dmeta), dmeta.name_length));
                    }
                    if (dmeta.next_sibling_offset != ROMFS_INVALID) {
                        dir_stack.push_back({dmeta.next_sibling_offset, parent_shader_dir});
                    }
                    if (dmeta.first_child_directory_offset != ROMFS_INVALID) {
                        dir_stack.push_back({dmeta.first_child_directory_offset, in_shader_dir});
                    }

                    u32 file_off = dmeta.first_file_offset;
                    std::size_t file_guard = 0;
                    while (file_off != ROMFS_INVALID &&
                           file_off + sizeof(LocalRomFSFileMeta) <= file_table.size() &&
                           ++file_guard < 200000) {
                        LocalRomFSFileMeta fmeta{};
                        std::memcpy(&fmeta, file_table.data() + file_off, sizeof(fmeta));
                        const u64 abs_off = static_cast<u64>(hdr.file_data_offset) + fmeta.file_data_offset;
                        const u64 len = fmeta.file_data_length;
                        if (len >= 0x40 && len <= (12u << 20) &&
                            abs_off + len <= romfs->GetSize()) {
                            std::string ext;
                            if (fmeta.name_length > 0 &&
                                file_off + sizeof(fmeta) + fmeta.name_length <= file_table.size()) {
                                ext = LowerAsciiExtFromUtf16(std::span<const u8>(
                                    file_table.data() + file_off + sizeof(fmeta),
                                    fmeta.name_length));
                            }
                            int prio = -1;
                            if (ext == ".shbin" || ext == ".bcsh" || ext == ".csh" ||
                                ext == ".vsh") {
                                prio = 0;
                            } else if (ext == ".bch" || ext == ".cgfx" || ext == ".bcres" ||
                                       ext == ".cro" || in_shader_dir) {
                                prio = 1;
                            } else if (len <= (4u << 20)) {
                                prio = 2;
                            }
                            if (prio >= 0) {
                                candidates.push_back(RomFileSpan{prio, abs_off, len});
                            }
                        }
                        file_off = fmeta.next_sibling_offset;
                    }
                }

                std::stable_sort(candidates.begin(), candidates.end(),
                                 [](const RomFileSpan& a, const RomFileSpan& b) {
                                     return a.prio < b.prio;
                                 });

                constexpr u64 MAX_ROMFS_SCAN_BYTES = 64ull << 20;
                constexpr auto MAX_SCAN_DURATION = std::chrono::milliseconds(2500);
                u64 bytes_scanned = 0;
                std::vector<u8> file_buf;
                for (const auto& cand : candidates) {
                    if (stop_loading) {
                        break;
                    }
                    if (bytes_scanned + cand.length > MAX_ROMFS_SCAN_BYTES) {
                        continue;
                    }
                    if (cand.prio > 0 &&
                        (std::chrono::steady_clock::now() - start_time) > MAX_SCAN_DURATION) {
                        break;
                    }
                    file_buf.resize(static_cast<size_t>(cand.length));
                    if (romfs->ReadFile(cand.offset, cand.length, file_buf.data()) == cand.length) {
                        bytes_scanned += cand.length;
                        CollectDVLBFromBuffer(file_buf, parent.profile, seen_spirv_ids,
                                              programmable_vertex_cache, jobs);
                    }
                }
            }
        }
    }

    if (!jobs.empty() && !stop_loading) {
        const std::size_t total = jobs.size();
        std::atomic<std::size_t> done{0};
        std::mutex cb_mutex;
        if (callback) {
            callback(VideoCore::LoadCallbackStage::Build, 0, total, "Vertex Shader");
        }
        for (auto& job : jobs) {
            parent.shader_workers.QueueWork([this, &job, &stop_loading, &done, total, &cb_mutex,
                                             &callback] {
                if (!stop_loading) {
                    job.spirv = CompileGLSL(job.glsl, vk::ShaderStageFlagBits::eVertex);
                    job.glsl.value.clear();
                    if (!job.spirv.empty()) {
                        job.module = CompileSPV(job.spirv, parent.instance.GetDevice());
                    }
                }
                const std::size_t cur = done.fetch_add(1, std::memory_order_relaxed) + 1;
                if (callback) {
                    std::scoped_lock lock(cb_mutex);
                    callback(VideoCore::LoadCallbackStage::Build, cur, total, "Vertex Shader");
                }
            });
        }
        parent.shader_workers.WaitForRequests();

        std::size_t compiled_vs = 0;
        for (auto& job : jobs) {
            if (!job.module) {
                continue;
            }
            if (stop_loading) {
                parent.instance.GetDevice().destroyShaderModule(job.module);
                continue;
            }
            auto [iter_prog, new_program] =
                programmable_vertex_cache.try_emplace(job.spirv_id, parent.instance);
            if (new_program) {
                iter_prog->second.module = job.module;
                iter_prog->second.MarkDone();
                AppendVSSPIRV(vs_cache, job.spirv, job.spirv_id);
                ++compiled_vs;
            } else {
                parent.instance.GetDevice().destroyShaderModule(job.module);
            }
        }
        LOG_INFO(Render_Vulkan, "Precompiled {} unique ROM vertex shaders in {} ms", compiled_vs,
                 std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - start_time)
                     .count());
    }

    // Also warm up universal common Trivial-VS UI/blit/fade fragment shaders and pipelines
    if (!stop_loading) {
        using Source = Pica::TexturingRegs::TevStageConfig::Source;
        using Op = Pica::TexturingRegs::TevStageConfig::Operation;
        Pica::RegsInternal base_regs{};
        base_regs.texturing.tev_stage0.color_op.Assign(Op::Replace);
        base_regs.texturing.tev_stage0.alpha_op.Assign(Op::Replace);
        base_regs.texturing.tev_stage0.color_source1.Assign(Source::PrimaryColor);
        base_regs.texturing.tev_stage0.alpha_source1.Assign(Source::PrimaryColor);

        Pica::RegsInternal tex_regs = base_regs;
        tex_regs.texturing.main_config.texture0_enable.Assign(1);
        tex_regs.texturing.tev_stage0.color_op.Assign(Op::Modulate);
        tex_regs.texturing.tev_stage0.alpha_op.Assign(Op::Modulate);
        tex_regs.texturing.tev_stage0.color_source1.Assign(Source::Texture0);
        tex_regs.texturing.tev_stage0.color_source2.Assign(Source::PrimaryColor);
        tex_regs.texturing.tev_stage0.alpha_source1.Assign(Source::Texture0);
        tex_regs.texturing.tev_stage0.alpha_source2.Assign(Source::PrimaryColor);

        const VertexLayout sw_layout = MakeCommonSoftwareLayout();
        for (const auto& tmpl_regs : {base_regs, tex_regs}) {
            for (const bool blend_on : {false, true}) {
                Pica::RegsInternal r = tmpl_regs;
                r.framebuffer.output_merger.alphablend_enable.Assign(blend_on ? 1 : 0);
                if (blend_on) {
                    r.framebuffer.output_merger.alpha_blending.blend_equation_rgb.Assign(
                        Pica::FramebufferRegs::BlendEquation::Add);
                    r.framebuffer.output_merger.alpha_blending.blend_equation_a.Assign(
                        Pica::FramebufferRegs::BlendEquation::Add);
                    r.framebuffer.output_merger.alpha_blending.factor_source_rgb.Assign(
                        Pica::FramebufferRegs::BlendFactor::SourceAlpha);
                    r.framebuffer.output_merger.alpha_blending.factor_dest_rgb.Assign(
                        Pica::FramebufferRegs::BlendFactor::OneMinusSourceAlpha);
                    r.framebuffer.output_merger.alpha_blending.factor_source_a.Assign(
                        Pica::FramebufferRegs::BlendFactor::SourceAlpha);
                    r.framebuffer.output_merger.alpha_blending.factor_dest_a.Assign(
                        Pica::FramebufferRegs::BlendFactor::OneMinusSourceAlpha);
                }

                const FSConfig fs_config{r};
                const u64 fs_hash = fs_config.Hash();
                auto [it_fs, new_fs] = fragment_shaders.try_emplace(fs_hash, parent.instance);
                if (new_fs) {
                    std::vector<u32> spirv;
                    if (parent.profile.vk_use_spirv_generator &&
                        !fs_config.UsesSpirvIncompatibleConfig()) {
                        spirv = SPIRV::GenerateFragmentShader(fs_config, parent.profile);
                    } else {
                        UserConfig user{};
                        const std::string code =
                            GLSL::GenerateFragmentShader(fs_config, user, parent.profile);
                        spirv = CompileGLSL(code, vk::ShaderStageFlagBits::eFragment);
                    }
                    it_fs->second.module = CompileSPV(spirv, parent.instance.GetDevice());
                    it_fs->second.MarkDone();
                    if (!it_fs->second.module) {
                        fragment_shaders.erase(it_fs);
                        continue;
                    }
                    AppendFSSPIRV(fs_cache, spirv, fs_hash);
                    FSConfigEntry fs_entry{.version = FSConfigEntry::EXPECTED_VERSION,
                                           .fs_config = fs_config};
                    AppendFSConfig(fs_cache, fs_entry, fs_hash);
                }

                for (const auto color_fmt :
                     {VideoCore::PixelFormat::RGBA8, VideoCore::PixelFormat::RGB565}) {
                    for (const auto depth_fmt :
                         {VideoCore::PixelFormat::D24S8, VideoCore::PixelFormat::Invalid}) {
                        PipelineInfo pinfo{};
                        pinfo.state.shader_ids[ProgramType::VS] = 0;
                        pinfo.state.shader_ids[ProgramType::FS] = fs_hash;
                        pinfo.state.shader_ids[ProgramType::GS] = 0;
                        pinfo.state.attachments.color = color_fmt;
                        pinfo.state.attachments.depth = depth_fmt;
                        pinfo.state.attachments.sample_count = 1;
                        pinfo.state.vertex_layout = sw_layout;
                        pinfo.state.rasterization.topology.Assign(
                            Pica::PipelineRegs::TriangleTopology::List);
                        pinfo.state.rasterization.cull_mode.Assign(
                            Pica::RasterizerRegs::CullMode::KeepAll);
                        pinfo.state.blending.blend_enable = blend_on ? 1 : 0;
                        pinfo.state.blending.color_write_mask = 0xF;
                        pinfo.state.blending.logic_op = Pica::FramebufferRegs::LogicOp::Copy;
                        pinfo.state.blending.color_blend_eq.Assign(
                            Pica::FramebufferRegs::BlendEquation::Add);
                        pinfo.state.blending.alpha_blend_eq.Assign(
                            Pica::FramebufferRegs::BlendEquation::Add);
                        pinfo.state.blending.src_color_blend_factor.Assign(
                            blend_on ? Pica::FramebufferRegs::BlendFactor::SourceAlpha
                                     : Pica::FramebufferRegs::BlendFactor::One);
                        pinfo.state.blending.dst_color_blend_factor.Assign(
                            blend_on ? Pica::FramebufferRegs::BlendFactor::OneMinusSourceAlpha
                                     : Pica::FramebufferRegs::BlendFactor::Zero);
                        pinfo.state.blending.src_alpha_blend_factor.Assign(
                            blend_on ? Pica::FramebufferRegs::BlendFactor::SourceAlpha
                                     : Pica::FramebufferRegs::BlendFactor::One);
                        pinfo.state.blending.dst_alpha_blend_factor.Assign(
                            blend_on ? Pica::FramebufferRegs::BlendFactor::OneMinusSourceAlpha
                                     : Pica::FramebufferRegs::BlendFactor::Zero);
                        pinfo.state.depth_stencil.depth_test_enable.Assign(
                            depth_fmt != VideoCore::PixelFormat::Invalid ? 1 : 0);
                        pinfo.state.depth_stencil.depth_write_enable.Assign(0);
                        pinfo.state.depth_stencil.depth_compare_op.Assign(
                            Pica::FramebufferRegs::CompareFunc::Always);

                        const u64 opt_hash = pinfo.state.OptimizedHash(parent.instance);
                        if (graphics_pipelines.find(opt_hash) != graphics_pipelines.end()) {
                            continue;
                        }
                        std::array<Shader*, MAX_SHADER_STAGES> stages = {
                            &parent.trivial_vertex_shader, &it_fs->second, nullptr};
                        auto [it_pl, inserted] = graphics_pipelines.try_emplace(opt_hash);
                        it_pl.value() = std::make_unique<GraphicsPipeline>(
                            parent.instance, parent.renderpass_cache, pinfo,
                            *parent.driver_pipeline_cache, *parent.pipeline_layout, stages,
                            &parent.pipeline_workers, &parent.pipelines_built_since_save);
                        if (!it_pl.value()->TryBuild(false)) {
                            loaded_cached_pipelines.push_back(it_pl.value().get());
                        }
                    }
                }
            }
        }
    }

    if (!stop_loading && parent.EnsureDirectories()) {
        const std::string tmp_path = marker_path + ".tmp";
        FileUtil::IOFile out_marker{tmp_path, "wb"};
        if (out_marker.IsOpen() &&
            out_marker.WriteBytes(&expected_marker, sizeof(expected_marker)) ==
                sizeof(expected_marker)) {
            out_marker.Close();
            FileUtil::Rename(tmp_path, marker_path);
        } else {
            out_marker.Close();
            FileUtil::Delete(tmp_path);
        }
    }
}

} // namespace Vulkan
