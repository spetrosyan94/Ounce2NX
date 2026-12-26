#pragma once

/*
 * Switch 2 SDK features with no Switch 1 service, and SDK calls that need an
 * older Switch 1 command (src/runtime/s2only.c): hook targets for the
 * graphics hook table, which installs every SDK hook.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void o2n_s2_audio_default_device(char *name);
int o2n_s2_audio_list_devices(char *names, int count);
uint32_t o2n_s2_audio_open_stream(void);

void o2n_s2_chat_gsv_initialize(void);
uint32_t o2n_s2_chat_display_open(void *display, const char *name);
uint32_t o2n_s2_chat_display_close(void *display);

uint64_t o2n_s2_stpl_memory_size(int type, int mode, int n);
uint32_t o2n_s2_stpl_initialize(int type, int mode, void *work, size_t size);
void o2n_s2_stpl_finalize(void);
void o2n_s2_stpl_create_displays(int n);
void *o2n_s2_stpl_native_window(int guest);
void o2n_s2_stpl_connection_state(uint32_t *state);
void o2n_s2_stpl_set_styles(uint32_t styles);
void o2n_s2_stpl_set_hold(uint32_t hold);
void o2n_s2_stpl_set_features(uint32_t features);
uint32_t o2n_s2_stpl_open_matchmake(void *session, const void *config);
void o2n_s2_stpl_close_session(void);
uint32_t o2n_s2_stpl_pad_styles(const void *id);
int o2n_s2_stpl_pad_states(void *out, int n, const void *id);
uint32_t o2n_s2_stpl_guest_hold(void);

void o2n_s2_jcms_initialize(void *work, size_t size);
void o2n_s2_jcms_finalize(void);
uint32_t o2n_s2_jcms_handle(const uint32_t *id, const uint32_t *type);
void o2n_s2_jcms_start(const uint32_t *handle);
void o2n_s2_jcms_state(void *out, const uint32_t *handle);
int o2n_s2_jcms_states(void *out, int n, const uint32_t *handle);
void o2n_s2_jcms_stop(const uint32_t *handle);
void o2n_s2_nmouse_initialize(void *work, size_t size, int w, int h);
void o2n_s2_nmouse_finalize(void);
void o2n_s2_nmouse_sources(uint32_t types);
bool o2n_s2_nmouse_merged(uint64_t *out);
int o2n_s2_nmouse_handles(void *out, int n, uint32_t id);
bool o2n_s2_nmouse_types(uint32_t *out, uint64_t handle);
bool o2n_s2_nmouse_states(int *count, void *out, int n, uint64_t handle);
void o2n_s2_nmouse_config(const void *config);
void o2n_s2_nmouse_initialize_type(void *work, size_t size, int w, int h, uint32_t type);
void o2n_s2_nmouse_set_ranges(int w, int h);
void o2n_s2_nmouse_get_ranges(int *w, int *h);
void o2n_s2_nmouse_restrict(void);
void o2n_s2_nmouse_area(int x, int y, int w, int h);
bool o2n_s2_nmouse_standard(uint64_t *out);
bool o2n_s2_nmouse_npad_id(uint32_t *out, uint64_t handle);
bool o2n_s2_nmouse_state(void *out, uint64_t handle);
bool o2n_s2_nmouse_enable(uint64_t handle, bool on);
bool o2n_s2_nmouse_position(uint64_t handle, int x, int y);

/* nn::nifm: the SDK functions the network profile hook calls. Boot finds
   them by name before the game runs; 0 when the game's SDK lacks one. */
#define O2N_S2_NIFM_GENERAL_SERVICE                                                                \
    "_ZN2nn4nifm6detail24GetGeneralServicePointerEPNS_2sf13SharedPointerINS1_15IGeneralServiceEEE"
#define O2N_S2_NIFM_CONVERT_V1                                                                     \
    "_ZN2nn4nifm6detail37ConvertNetworkProfileDataToNifmFromSfEPNS0_20NetworkProfileDataV2ERKNS1_" \
    "2sf20NetworkProfileDataV1E"
typedef struct {
    uint64_t general_service; /* GetGeneralServicePointer(SharedPointer<IGeneralService>*) */
    uint64_t convert_v1;      /* NetworkProfileDataV2 from sf::NetworkProfileDataV1 */
} O2nS2Nifm;
void o2n_s2_nifm_set_sdk(const O2nS2Nifm *sdk);
/* Whether the four instructions at a proxy thunk are command 5's. */
bool o2n_s2_nifm_is_cmd5(const uint32_t *thunk);
/* nn::nifm::GetCurrentNetworkProfile(NetworkProfileDataV2*) */
uint32_t o2n_s2_nifm_current_profile(void *out);
