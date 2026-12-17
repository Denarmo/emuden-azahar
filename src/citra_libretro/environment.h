// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <cstdint>
#include "common/logging/backend.h"
#include "common/logging/filter.h"
#include "common/logging/log.h"
#include "common/settings.h"
#include "core/core.h"
#include "libretro.h"

#ifndef RETRO_ENVIRONMENT_SET_VIDEO_VIEWS
#define RETRO_ENVIRONMENT_SET_VIDEO_VIEWS (95 | RETRO_ENVIRONMENT_EXPERIMENTAL)
#define RETRO_ENVIRONMENT_GET_VIDEO_VIEWS_STATUS (96 | RETRO_ENVIRONMENT_EXPERIMENTAL)
#define RETRO_VIDEO_VIEWS_STATUS_PRESENTS (1 << 0)
#define RETRO_VIDEO_VIEWS_STATUS_STEREO (1 << 1)
#define RETRO_VIDEO_VIEW_EYE_NONE 0
#define RETRO_VIDEO_VIEW_EYE_LEFT 1
#define RETRO_VIDEO_VIEW_EYE_RIGHT 2
#define RETRO_VIDEO_VIEWS_MAX 8

struct retro_video_view {
    unsigned x;
    unsigned y;
    unsigned width;
    unsigned height;
    unsigned screen;
    unsigned eye;
    float aspect_ratio;
};

struct retro_video_views {
    const struct retro_video_view* views;
    unsigned num_views;
    unsigned flags;
};
#endif

#ifndef RETRO_ENVIRONMENT_SET_LOADING_PROGRESS
#define RETRO_ENVIRONMENT_SET_LOADING_PROGRESS (97 | RETRO_ENVIRONMENT_EXPERIMENTAL)
struct retro_loading_progress {
    bool active;
    const char* stage;
    const char* text;
    uint32_t done;
    uint32_t total;
    bool indeterminate;
    bool* cancel_requested;
};
#endif

namespace LibRetro {

/// May fetch a framebuffer that can be rendered into for software rendering
/// @see RETRO_ENVIRONMENT_GET_CURRENT_SOFTWARE_FRAMEBUFFER
/// @see retro_framebuffer
/// @see retro_video_refresh_t
bool GetSoftwareFramebuffer(retro_framebuffer* fb, int width, int height);

/// Calls back to LibRetro to upload a particular video frame.
/// @see retro_video_refresh_t
void UploadVideoFrame(const void* data, unsigned width, unsigned height, size_t pitch);

/// Calls back to LibRetro to poll input.
/// @see retro_input_poll_t
void PollInput();

/// Gets the sensor interface for motion input
bool GetSensorInterface(struct retro_sensor_interface* sensor_interface);

/// Gets the microphone interface for audio input
bool GetMicrophoneInterface(struct retro_microphone_interface* mic_interface);

/// Sets the environmental variables used for settings.
bool SetVariables(const retro_variable vars[]);

/// Sets the core options using the v2 interface with categories.
bool SetCoreOptionsV2(const retro_core_options_v2* options);

/// Sets the core options using the v1 interface.
bool SetCoreOptionsV1(const retro_core_option_definition* options);

/// Gets the core options version supported by the frontend.
bool GetCoreOptionsVersion(unsigned* version);

bool SetHWSharedContext(void);

/// Returns the LibRetro save directory, or a empty string if one doesn't exist.
std::string GetSaveDir();

/// Returns the LibRetro system directory, or a empty string if one doesn't exist.
std::string GetSystemDir();

/// Fetches a variable by key name.
std::string FetchVariable(std::string key, std::string def);

/// Returns a logging backend, or null if the frontend refuses to provide one.
retro_log_printf_t GetLoggingBackend();

/// Returns graphics api based on global frontend setting
Settings::GraphicsAPI GetPreferredRenderer();

/// Displays information about the kinds of controllers that this Citra recreates.
bool SetControllerInfo(const retro_controller_info info[]);

/// Sets the memory maps for the core.
bool SetMemoryMaps(const retro_memory_map* map);

/// Sets the framebuffer pixel format.
bool SetPixelFormat(const retro_pixel_format fmt);

/// Sets the H/W rendering context.
bool SetHWRenderer(retro_hw_render_callback* cb);

/// Gets the H/W rendering interface.
bool GetHWRenderInterface(void** interface);

/// Sets the H/W rendering context negotiation interface.
bool SetHWRenderContextNegotiationInterface(void** interface);

/// Sets the async audio callback.
bool SetAudioCallback(retro_audio_callback* cb);

/// Sets the frame time callback.
bool SetFrameTimeCallback(retro_frame_time_callback* cb);

/// Set the size of the new screen buffer.
bool SetGeometry(retro_system_av_info* cb);

/// Tells LibRetro what input buttons are labelled on the 3DS.
bool SetInputDescriptors(const retro_input_descriptor desc[]);

/// Returns the current status of a input.
int16_t CheckInput(unsigned port, unsigned device, unsigned index, unsigned id);

/// Called when the emulator environment is ready to be configured.
void OnConfigureEnvironment();

/// Submits audio frames to LibRetro.
/// @see retro_audio_sample_batch_t
void SubmitAudio(const int16_t* data, size_t frames);

/// Checks to see if the frontend configuration has been updated.
bool HasUpdatedConfig();

/// Returns the current framebuffer.
uintptr_t GetFramebuffer();

/// Sets the callback used by GetFramebuffer().
void SetFramebufferCallback(retro_hw_get_current_framebuffer_t cb);

/// Queries EmuDEN dual-screen / video-views presentation status.
unsigned GetVideoViewsStatus();

/// Publishes screen rectangles for multi-screen presentation.
bool SetVideoViews(const struct retro_video_views* views);

/// Reports loading/shader-precompilation progress to EmuDEN or compatible frontends.
bool SetLoadingProgress(const struct retro_loading_progress* progress);

/// Tells the frontend that we are done.
bool Shutdown();

/// Displays the specified message to the screen.
bool DisplayMessage(const char* sg);

/// Sets serialization quirks for the core.
bool SetSerializationQuirks(uint64_t quirks);

#ifdef HAVE_LIBRETRO_VFS
void SetVFSCallback(struct retro_vfs_interface_info* vfs_iface_info);
#endif

#ifdef IOS
bool CanUseJIT();
#endif

} // namespace LibRetro
