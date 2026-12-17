// Copyright 2026 EmuDEN / DenPocket
// Licensed under GPLv3 or any later version
#pragma once

#include <stddef.h>
#include "libretro.h"

#ifdef DENPOCKET_EMBEDDED
// Rename Azahar's libretro symbols cleanly when embedded statically inside DenPocket.
#define retro_api_version azahar_retro_api_version
#define retro_get_system_info azahar_retro_get_system_info
#define retro_get_system_av_info azahar_retro_get_system_av_info
#define retro_init azahar_retro_init
#define retro_deinit azahar_retro_deinit
#define retro_set_environment azahar_retro_set_environment
#define retro_set_video_refresh azahar_retro_set_video_refresh
#define retro_set_audio_sample azahar_retro_set_audio_sample
#define retro_set_audio_sample_batch azahar_retro_set_audio_sample_batch
#define retro_set_input_poll azahar_retro_set_input_poll
#define retro_set_input_state azahar_retro_set_input_state
#define retro_set_controller_port_device azahar_retro_set_controller_port_device
#define retro_reset azahar_retro_reset
#define retro_run azahar_retro_run
#define retro_serialize_size azahar_retro_serialize_size
#define retro_serialize azahar_retro_serialize
#define retro_unserialize azahar_retro_unserialize
#define retro_cheat_reset azahar_retro_cheat_reset
#define retro_cheat_set azahar_retro_cheat_set
#define retro_load_game azahar_retro_load_game
#define retro_load_game_special azahar_retro_load_game_special
#define retro_unload_game azahar_retro_unload_game
#define retro_get_region azahar_retro_get_region
#define retro_get_memory_data azahar_retro_get_memory_data
#define retro_get_memory_size azahar_retro_get_memory_size
#endif

#ifdef __cplusplus
extern "C" {
#endif

unsigned azahar_retro_api_version(void);
void azahar_retro_get_system_info(struct retro_system_info* info);
void azahar_retro_get_system_av_info(struct retro_system_av_info* info);
void azahar_retro_init(void);
void azahar_retro_deinit(void);
void azahar_retro_set_environment(retro_environment_t cb);
void azahar_retro_set_video_refresh(retro_video_refresh_t cb);
void azahar_retro_set_audio_sample(retro_audio_sample_t cb);
void azahar_retro_set_audio_sample_batch(retro_audio_sample_batch_t cb);
void azahar_retro_set_input_poll(retro_input_poll_t cb);
void azahar_retro_set_input_state(retro_input_state_t cb);
void azahar_retro_set_controller_port_device(unsigned port, unsigned device);
void azahar_retro_reset(void);
void azahar_retro_run(void);
size_t azahar_retro_serialize_size(void);
bool azahar_retro_serialize(void* data, size_t size);
bool azahar_retro_unserialize(const void* data, size_t size);
void azahar_retro_cheat_reset(void);
void azahar_retro_cheat_set(unsigned index, bool enabled, const char* code);
bool azahar_retro_load_game(const struct retro_game_info* info);
bool azahar_retro_load_game_special(unsigned game_type, const struct retro_game_info* info, size_t num_info);
void azahar_retro_unload_game(void);
unsigned azahar_retro_get_region(void);
void* azahar_retro_get_memory_data(unsigned id);
size_t azahar_retro_get_memory_size(unsigned id);

#ifdef __cplusplus
}
#endif
