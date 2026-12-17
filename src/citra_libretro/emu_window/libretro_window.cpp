// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#ifdef ENABLE_OPENGL
#include <glad/glad.h>
#endif
#include <libretro.h>

#include "audio_core/audio_types.h"
#include "citra_libretro/citra_libretro.h"
#include "citra_libretro/core_settings.h"
#include "citra_libretro/environment.h"
#include "citra_libretro/input/input_factory.h"
#include "common/settings.h"
#include "core/3ds.h"
#ifdef ENABLE_OPENGL
#include "video_core/renderer_opengl/gl_state.h"
#endif
#include "video_core/gpu.h"
#include "video_core/renderer_software/renderer_software.h"

#ifdef ENABLE_OPENGL
/// LibRetro expects a "default" GL state.
void ResetGLState() {
    // Reset internal state.
    OpenGL::OpenGLState state{};
    state.Apply();

    // Clean up global state.
    if (!Settings::values.use_gles) {
        glLogicOp(GL_COPY);
    }

    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glDepthMask(GL_TRUE);

    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

    glDisable(GL_STENCIL_TEST);
    glStencilFunc(GL_ALWAYS, 0, 0xFFFFFFFF);

    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ZERO);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFuncSeparate(GL_ONE, GL_ZERO, GL_ONE, GL_ZERO);
    glBlendColor(0, 0, 0, 0);

    glDisable(GL_COLOR_LOGIC_OP);

    glDisable(GL_DITHER);

    glDisable(GL_CULL_FACE);
    glCullFace(GL_BACK);

    glActiveTexture(GL_TEXTURE0);
}
#endif

EmuWindow_LibRetro::EmuWindow_LibRetro() {
    strict_context_required = true;
    window_info.type = Frontend::WindowSystemType::LibRetro;
}

EmuWindow_LibRetro::~EmuWindow_LibRetro() {}

void EmuWindow_LibRetro::SwapBuffers() {
    if (suppressPresentation)
        return;
    submittedFrame = true;
    SyncVideoViews(false);

    switch (Settings::values.graphics_api.GetValue()) {
    case Settings::GraphicsAPI::OpenGL: {
#ifdef ENABLE_OPENGL
        auto current_state = OpenGL::OpenGLState::GetCurState();
        ResetGLState();
        if (enableEmulatedPointer && tracker) {
            tracker->Render(width, height);
        }
        LibRetro::UploadVideoFrame(RETRO_HW_FRAME_BUFFER_VALID, static_cast<unsigned>(width),
                                   static_cast<unsigned>(height), 0);
        current_state.Apply();
#endif
        break;
    }
    case Settings::GraphicsAPI::Vulkan: {
#ifdef ENABLE_VULKAN
        // Cursor is drawn inside the Vulkan render pass (RendererVulkan::DrawCursor)
        LibRetro::UploadVideoFrame(RETRO_HW_FRAME_BUFFER_VALID, static_cast<unsigned>(width),
                                   static_cast<unsigned>(height), 0);
#endif
        break;
    }
    case Settings::GraphicsAPI::Software: {
        retro_framebuffer fb;
        u8* data;
        size_t pitch;
        bool did_malloc = false;
        if (LibRetro::GetSoftwareFramebuffer(&fb, width, height)) {
            data = static_cast<u8*>(fb.data);
            pitch = fb.pitch;
        } else {
            pitch = static_cast<size_t>(width) * 4;
            data = static_cast<u8*>(calloc(1, pitch * height));
            did_malloc = true;
        }

        std::memset(data, 0, pitch * height);

        auto& system = Core::System::GetInstance();
        const auto& renderer = static_cast<SwRenderer::RendererSoftware&>(system.GPU().Renderer());
        const auto& layout = GetFramebufferLayout();

        // Blit a single screen from ScreenInfo (column-major RGBA) to the
        // output buffer (row-major XRGB8888), rotating and scaling as needed.
        // The 3DS framebuffer is portrait-oriented; ScreenInfo stores pixels
        // column-major so the transpose gives us the landscape orientation:
        //   display (dx, dy) -> ScreenInfo (x=dy, y=dx)
        auto blit_screen = [&](VideoCore::ScreenId screen_id, const Common::Rectangle<u32>& rect,
                               float opacity) {
            const auto& info = renderer.Screen(screen_id);
            if (info.pixels.empty())
                return;

            const u32 rect_w = rect.GetWidth();
            const u32 rect_h = rect.GetHeight();
            if (rect_w == 0 || rect_h == 0)
                return;

            // Landscape display dimensions (transposed from portrait storage)
            const u32 native_w = info.height;
            const u32 native_h = info.width;
            const bool blend = opacity < 0.99f;
            const u32 alpha = static_cast<u32>(std::clamp(opacity, 0.0f, 1.0f) * 256.0f);
            const u32 inv_alpha = 256u - alpha;

            for (u32 oy = 0; oy < rect_h; oy++) {
                for (u32 ox = 0; ox < rect_w; ox++) {
                    const u32 dx = ox * native_w / rect_w;
                    const u32 dy = oy * native_h / rect_h;

                    const u32 src_off = (dy * info.height + dx) * 4;
                    if (src_off + 3 >= info.pixels.size())
                        continue;

                    const u8* src = info.pixels.data() + src_off;
                    const size_t dst_off = static_cast<size_t>(rect.top + oy) * pitch +
                                           static_cast<size_t>(rect.left + ox) * 4;

                    // RGBA -> XRGB8888 (little-endian: B, G, R, 0)
                    if (blend) {
                        data[dst_off + 0] = static_cast<u8>((src[2] * alpha + data[dst_off + 0] * inv_alpha) >> 8);
                        data[dst_off + 1] = static_cast<u8>((src[1] * alpha + data[dst_off + 1] * inv_alpha) >> 8);
                        data[dst_off + 2] = static_cast<u8>((src[0] * alpha + data[dst_off + 2] * inv_alpha) >> 8);
                    } else {
                        data[dst_off + 0] = src[2];
                        data[dst_off + 1] = src[1];
                        data[dst_off + 2] = src[0];
                    }
                    data[dst_off + 3] = 0;
                }
            }
        };

        if (layout.top_screen_enabled) {
            blit_screen(VideoCore::ScreenId::TopLeft, layout.top_screen, layout.top_opacity);
        }
        if (layout.bottom_screen_enabled) {
            blit_screen(VideoCore::ScreenId::Bottom, layout.bottom_screen, layout.bottom_opacity);
        }

        // Software cursor rendering with framebuffer access
        if (enableEmulatedPointer && tracker) {
            tracker->Render(width, height, data);
        }

        LibRetro::UploadVideoFrame(data, static_cast<unsigned>(width),
                                   static_cast<unsigned>(height), pitch);
        if (did_malloc)
            free(data);
        break;
    }
    }
}

void EmuWindow_LibRetro::SetupFramebuffer() {
    if (Settings::values.graphics_api.GetValue() != Settings::GraphicsAPI::OpenGL)
        return;

#ifdef ENABLE_OPENGL
    // TODO: Expose interface in renderer_opengl to configure this in it's internal state
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(LibRetro::GetFramebuffer()));

    // glClear can be a slow path - skip clearing if we don't need to.
    if (doCleanFrame) {
        glClear(GL_COLOR_BUFFER_BIT);

        doCleanFrame = false;
    }
#endif
}

void EmuWindow_LibRetro::PollEvents() {
    // The software renderer doesn't call render_window.SwapBuffers() — standalone
    // frontends (Qt/SDL) use separate presentation threads that pull from screen_infos
    // instead. In libretro there's no such thread, so we present here: PollEvents is
    // called from EndFrame() during each VBlank, right after PrepareRenderTarget has
    // filled the screen pixel buffers.
    if (Settings::values.graphics_api.GetValue() == Settings::GraphicsAPI::Software) {
        SwapBuffers();
    }

    LibRetro::PollInput();

    // TODO: Poll for right click for motion emu

    if (LibRetro::settings.fulldex_single_active && LibRetro::settings.fulldex_override_mode == 1 &&
        LibRetro::settings.enable_touch_touchscreen &&
        LibRetro::CheckInput(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_PRESSED) &&
        width > 0 && height > 0) {
        const auto pointerX =
            LibRetro::CheckInput(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_X);
        const auto pointerY =
            LibRetro::CheckInput(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_Y);
        const int newX = static_cast<int>((pointerX + 0x7fff) / static_cast<float>(0x7fff * 2) * width);
        const int newY =
            static_cast<int>((pointerY + 0x7fff) / static_cast<float>(0x7fff * 2) * height);
        if (newX >= width * 60 / 100 && newY >= height * 60 / 100) {
            LibRetro::settings.fulldex_override_mode = 0;
            ApplyFulldexSingleLayout(true);
        }
    }

    if (enableEmulatedPointer && tracker) {
        tracker->Update(width, height, GetFramebufferLayout());

        if (tracker->IsPressed()) {
            auto mousePos = tracker->GetPressedPosition();

            if (hasTouched) {
                TouchMoved(mousePos.first, mousePos.second);
            } else {
                TouchPressed(mousePos.first, mousePos.second);
                hasTouched = true;
            }
        } else if (hasTouched) {
            hasTouched = false;
            TouchReleased();
        }
    }
}

void EmuWindow_LibRetro::MakeCurrent() {
    // They don't get any say in the matter - GL context is always current!
}

void EmuWindow_LibRetro::DoneCurrent() {
    // They don't get any say in the matter - GL context is always current!
}

void EmuWindow_LibRetro::OnMinimalClientAreaChangeRequest(std::pair<u32, u32> _minimal_size) {}

LayoutGeometry ComputeLayoutGeometry() {
    unsigned baseX;
    unsigned baseY;
    bool emulated_pointer = true;

    float scaling = Settings::values.resolution_factor.GetValue();
    if (LibRetro::settings.fulldex_single_active) {
        baseX = static_cast<unsigned>(Core::kScreenTopWidth * scaling);
        baseY = static_cast<unsigned>(Core::kScreenTopHeight * scaling);
        return {baseX, baseY, true};
    }

    bool swapped = Settings::values.swap_screen.GetValue();

    switch (Settings::values.layout_option.GetValue()) {
    case Settings::LayoutOption::SingleScreen:
        if (swapped) { // Bottom screen visible
            baseX = Core::kScreenBottomWidth;
            baseY = Core::kScreenBottomHeight;
        } else { // Top screen visible
            baseX = Core::kScreenTopWidth;
            baseY = Core::kScreenTopHeight;
            emulated_pointer = false;
        }
        baseX *= scaling;
        baseY *= scaling;
        break;
    case Settings::LayoutOption::LargeScreen:
        if (swapped) { // Bottom screen biggest
            baseX = Core::kScreenBottomWidth + Core::kScreenTopWidth / 4;
            baseY = Core::kScreenBottomHeight;
        } else { // Top screen biggest
            baseX = Core::kScreenTopWidth + Core::kScreenBottomWidth / 4;
            baseY = Core::kScreenTopHeight;
        }

        if (scaling < 4) {
            // Unfortunately, to get this aspect ratio correct (and have non-blurry 1x scaling),
            //  we have to have a pretty large buffer for the minimum ratio.
            baseX *= 4;
            baseY *= 4;
        } else {
            baseX *= scaling;
            baseY *= scaling;
        }
        break;
    case Settings::LayoutOption::SideScreen:
        baseX = Core::kScreenBottomWidth + Core::kScreenTopWidth;
        baseY = Core::kScreenTopHeight;
        baseX *= scaling;
        baseY *= scaling;
        break;
    case Settings::LayoutOption::Default:
    default:
        baseX = Core::kScreenTopWidth;
        baseY = Core::kScreenTopHeight + Core::kScreenBottomHeight;
        baseX *= scaling;
        baseY *= scaling;
        break;
    }

    return {baseX, baseY, emulated_pointer};
}

void EmuWindow_LibRetro::ApplyFulldexSingleLayout(bool force) {
    if (width <= 0 || height <= 0) {
        return;
    }
    const int ovr = LibRetro::settings.fulldex_override_mode;
    const int state_key = (ovr << 2) | (fulldex_menu_mode ? 1 : 0);
    if (!force && state_key == last_fulldex_state) {
        return;
    }
    last_fulldex_state = state_key;

    const u32 W = static_cast<u32>(width);
    const u32 H = static_cast<u32>(height);
    Layout::FramebufferLayout layout{};
    layout.width = W;
    layout.height = H;
    layout.is_rotated = true;
    layout.render_3d_mode = get3DMode();
    layout.top_opacity = 1.0f;

    if (ovr == 1) { // TopOnly
        layout.top_screen_enabled = true;
        layout.top_screen = {0, 0, W, H};
        layout.bottom_screen_enabled = false;
        layout.bottom_screen = {0, 0, 0, 0};
        layout.bottom_opacity = 0.0f;
    } else if (ovr == 2) { // BottomOnly
        layout.top_screen_enabled = false;
        layout.top_screen = {0, 0, 0, 0};
        const u32 bh = H;
        const u32 bw = std::min(W, (bh * 4) / 3);
        const u32 bx = (W - bw) / 2;
        layout.bottom_screen_enabled = true;
        layout.bottom_screen = {bx, 0, bx + bw, bh};
        layout.bottom_opacity = 1.0f;
    } else if (fulldex_menu_mode) { // 2D menu split (Title, Bag, Party, PC Box, Save, Naming)
        const u32 pad = std::max<u32>(2, H / 48);
        u32 bw = (W * 56) / 100;
        const u32 bh = std::min(H - pad * 2, (bw * 3) / 4);
        bw = (bh * 4) / 3;
        const u32 bx = W - bw - pad;
        const u32 by = (H - bh) / 2;

        const u32 avail_tw = (bx > pad * 2) ? (bx - pad * 2) : (W / 3);
        const u32 th = std::min(H - pad * 2, (avail_tw * 3) / 5);
        const u32 tw = std::min(avail_tw, (th * 5) / 3);
        const u32 tx = pad;
        const u32 ty = (H - th) / 2;

        layout.top_screen_enabled = true;
        layout.top_screen = {tx, ty, tx + tw, ty + th};
        layout.bottom_screen_enabled = true;
        layout.bottom_screen = {bx, by, bx + bw, by + bh};
        layout.bottom_opacity = 1.0f;
    } else { // 3D Overworld / Battle: fullscreen top + docked bottom-right touch PiP
        const u32 pad = std::max<u32>(2, H / 48);
        const u32 bh = std::max<u32>(24, (H * 36) / 100);
        const u32 bw = std::min(W - pad * 2, (bh * 4) / 3);
        const u32 bx = W - bw - pad;
        const u32 by = H - bh - pad;

        layout.top_screen_enabled = true;
        layout.top_screen = {0, 0, W, H};
        layout.bottom_screen_enabled = true;
        layout.bottom_screen = {bx, by, bx + bw, by + bh};
        layout.bottom_opacity = 0.92f;
    }

    NotifyFramebufferLayoutChanged(layout);
    doCleanFrame = true;
}

void EmuWindow_LibRetro::TickFulldexSingleLayout(u32 last_frame_draw_calls) {
    if (!LibRetro::settings.fulldex_single_active) {
        return;
    }
    if (last_frame_draw_calls > 0) {
        fulldex_zero_3d_streak = 0;
        fulldex_menu_mode = false;
    } else if (++fulldex_zero_3d_streak >= 10) {
        fulldex_menu_mode = true;
    }
    ApplyFulldexSingleLayout(false);
}

void EmuWindow_LibRetro::UpdateLayout() {
    auto geom = ComputeLayoutGeometry();
    unsigned baseX = geom.width;
    unsigned baseY = geom.height;
    enableEmulatedPointer = geom.emulated_pointer;

    // Update Libretro with our status
    struct retro_system_av_info info{};
    info.timing.fps = 60.0;
    info.timing.sample_rate = AudioCore::native_sample_rate;
    info.geometry.aspect_ratio = (float)baseX / (float)baseY;
    info.geometry.base_width = baseX;
    info.geometry.base_height = baseY;
    info.geometry.max_width = baseX;
    info.geometry.max_height = baseY;
    if (!LibRetro::SetGeometry(&info)) {
        LOG_CRITICAL(Frontend, "Failed to update 3DS layout in frontend!");
    }

    width = baseX;
    height = baseY;

    if (LibRetro::settings.fulldex_single_active) {
        fulldex_zero_3d_streak = 0;
        fulldex_menu_mode = false;
        last_fulldex_state = -1;
        ApplyFulldexSingleLayout(true);
    } else {
        UpdateCurrentFramebufferLayout(baseX, baseY);
    }
    SyncVideoViews(true);

    doCleanFrame = true;
}

void EmuWindow_LibRetro::SyncVideoViews(bool force) {
    const unsigned status = LibRetro::GetVideoViewsStatus();
    const auto& layout = GetFramebufferLayout();
    const bool wants_views = !LibRetro::settings.fulldex_single_active &&
                             (status & RETRO_VIDEO_VIEWS_STATUS_PRESENTS) != 0 &&
                             layout.top_screen_enabled && layout.bottom_screen_enabled &&
                             layout.top_screen.GetWidth() > 0 && layout.top_screen.GetHeight() > 0 &&
                             layout.bottom_screen.GetWidth() > 0 && layout.bottom_screen.GetHeight() > 0;
    if (wants_views) {
        const unsigned tx = layout.top_screen.left;
        const unsigned ty = layout.top_screen.top;
        const unsigned tw = layout.top_screen.GetWidth();
        const unsigned th = layout.top_screen.GetHeight();
        const unsigned bx = layout.bottom_screen.left;
        const unsigned by = layout.bottom_screen.top;
        const unsigned bw = layout.bottom_screen.GetWidth();
        const unsigned bh = layout.bottom_screen.GetHeight();
        const bool same = !force && last_views_active && last_views_w == width && last_views_h == height &&
                          last_top_x == tx && last_top_y == ty && last_top_w == tw && last_top_h == th &&
                          last_bot_x == bx && last_bot_y == by && last_bot_w == bw && last_bot_h == bh;
        if (!same) {
            struct retro_video_view view_list[2]{};
            view_list[0].x = tx;
            view_list[0].y = ty;
            view_list[0].width = tw;
            view_list[0].height = th;
            view_list[0].screen = 0;
            view_list[0].eye = RETRO_VIDEO_VIEW_EYE_NONE;
            view_list[0].aspect_ratio = 400.0f / 240.0f;

            view_list[1].x = bx;
            view_list[1].y = by;
            view_list[1].width = bw;
            view_list[1].height = bh;
            view_list[1].screen = 1;
            view_list[1].eye = RETRO_VIDEO_VIEW_EYE_NONE;
            view_list[1].aspect_ratio = 320.0f / 240.0f;

            struct retro_video_views views{view_list, 2, 0};
            if (LibRetro::SetVideoViews(&views)) {
                last_views_active = true;
                last_views_w = width;
                last_views_h = height;
                last_top_x = tx;
                last_top_y = ty;
                last_top_w = tw;
                last_top_h = th;
                last_bot_x = bx;
                last_bot_y = by;
                last_bot_w = bw;
                last_bot_h = bh;
            }
        }
    } else if (last_views_active) {
        struct retro_video_views empty{nullptr, 0, 0};
        LibRetro::SetVideoViews(&empty);
        last_views_active = false;
    }
}

bool EmuWindow_LibRetro::NeedsClearing() const {
    // We manage this ourselves.
    return false;
}

bool EmuWindow_LibRetro::HasSubmittedFrame() {
    bool state = submittedFrame;
    submittedFrame = false;
    return state;
}

void EmuWindow_LibRetro::CreateContext() {
    tracker = std::make_unique<LibRetro::Input::MouseTracker>();

    doCleanFrame = true;
}

void EmuWindow_LibRetro::DestroyContext() {
    tracker = nullptr;
}

Frontend::EmuWindow::CursorInfo EmuWindow_LibRetro::GetCursorInfo() const {
    if (enableEmulatedPointer && tracker) {
        return tracker->GetCursorInfo();
    }
    return {};
}
