#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

#include "btstack.h"
#include "freeaptx.h"
#include "ldacBT.h"
#include "wasapi_out.h"
#include "intel_fw_loader.h"

int btstack_main(int argc, const char *argv[]);

/* Sony LDAC: Vendor 0x0000012D, Codec 0x00AA, 44.1/48 kHz only (0x30, caps out 88.2/96 kHz), Stereo/Dual/Mono (0x07) */
static const uint8_t ldac_capabilities[8] = {
    0x2D, 0x01, 0x00, 0x00,
    0xAA, 0x00,
    0x30,
    0x07
};
static uint8_t ldac_config[8];

/* Qualcomm aptX HD: Vendor 0x000000D7, Codec 0x0024, 44.1/48 kHz (0x30) | Stereo (0x02) */
static const uint8_t aptxhd_capabilities[11] = {
    0xD7, 0x00, 0x00, 0x00,
    0x24, 0x00,
    0x32,
    0x00, 0x00, 0x00, 0x00
};
static uint8_t aptxhd_config[11];

/* Qualcomm aptX Classic: Vendor 0x0000004F, Codec 0x0001, 44.1/48 kHz (0x30) | Stereo (0x02) */
static const uint8_t aptx_capabilities[7] = {
    0x4F, 0x00, 0x00, 0x00,
    0x01, 0x00,
    0x32
};
static uint8_t aptx_config[7];

/* Mandatory SBC fallback */
static const uint8_t sbc_capabilities[4] = {
    0xFF, 0xFF, 2, 53
};
static uint8_t sbc_config[4];

static uint8_t g_ldac_seid   = 0;
static uint8_t g_aptxhd_seid = 0;
static uint8_t g_aptx_seid   = 0;
static uint8_t g_sbc_seid    = 0;

static HANDLE_LDAC_BT g_ldac_handle = NULL;
static int g_ldac_channels = 2;
static int g_ldac_channel_mode = LDACBT_CHANNEL_MODE_STEREO;
static uint32_t g_ldac_sample_rate = 0;
static uint32_t g_ldac_last_bitrate = 0;
static float g_ldac_pcm_buf[2048];

static struct aptx_context *g_aptx_ctx = NULL;
static btstack_sbc_decoder_state_t g_sbc_state;
static uint8_t g_pcm24_buf[16384];

static uint8_t sdp_a2dp_sink_service_buffer[180];
static uint8_t sdp_avrcp_target_service_buffer[180];
static uint8_t sdp_avrcp_controller_service_buffer[220];
static btstack_packet_callback_registration_t hci_event_cb;

/* Pairing / Auto-reconnect / AVRCP state */
static int g_auto_connect = 1;
static int g_a2dp_connected = 0;
static uint16_t g_a2dp_cid = 0;
static uint16_t g_avrcp_cid = 0;
static int g_avrcp_playing = 0;
static char g_track_title[128] = "";
static char g_track_artist[128] = "";
static bd_addr_t g_last_peer_addr;
static int g_has_last_peer = 0;
static btstack_timer_source_t g_reconnect_timer;
static btstack_timer_source_t g_cmd_poll_timer;

/* Stdin control commands from Cutlat Windows GUI */
enum {
    CMD_NONE = 0,
    CMD_PLAY,
    CMD_PAUSE,
    CMD_TOGGLE,
    CMD_NEXT,
    CMD_PREV,
    CMD_CONNECT,
    CMD_DISCONNECT
};
static volatile LONG g_pending_cmd = CMD_NONE;

static void emit_track_status(void) {
    if (g_track_artist[0] && g_track_title[0]) {
        printf("BT_STATUS: TRACK %s - %s\n", g_track_artist, g_track_title);
    } else if (g_track_title[0]) {
        printf("BT_STATUS: TRACK %s\n", g_track_title);
    } else {
        printf("BT_STATUS: TRACK \n");
    }
}

static DWORD WINAPI stdin_cmd_thread_proc(LPVOID arg) {
    (void)arg;
    char line[128];
    while (fgets(line, sizeof(line), stdin) != NULL) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n' || line[len - 1] == ' ')) {
            line[--len] = '\0';
        }
        if (strcmp(line, "PLAY") == 0) {
            InterlockedExchange(&g_pending_cmd, CMD_PLAY);
        } else if (strcmp(line, "PAUSE") == 0) {
            InterlockedExchange(&g_pending_cmd, CMD_PAUSE);
        } else if (strcmp(line, "TOGGLE") == 0) {
            InterlockedExchange(&g_pending_cmd, CMD_TOGGLE);
        } else if (strcmp(line, "NEXT") == 0) {
            InterlockedExchange(&g_pending_cmd, CMD_NEXT);
        } else if (strcmp(line, "PREV") == 0) {
            InterlockedExchange(&g_pending_cmd, CMD_PREV);
        } else if (strcmp(line, "CONNECT") == 0) {
            InterlockedExchange(&g_pending_cmd, CMD_CONNECT);
        } else if (strcmp(line, "DISCONNECT") == 0) {
            InterlockedExchange(&g_pending_cmd, CMD_DISCONNECT);
        }
    }
    return 0;
}

static void cmd_poll_timer_handler(btstack_timer_source_t *ts) {
    LONG cmd = InterlockedExchange(&g_pending_cmd, CMD_NONE);
    if (cmd != CMD_NONE) {
        switch (cmd) {
            case CMD_PLAY:
                if (g_avrcp_cid) avrcp_controller_play(g_avrcp_cid);
                break;
            case CMD_PAUSE:
                if (g_avrcp_cid) avrcp_controller_pause(g_avrcp_cid);
                break;
            case CMD_TOGGLE:
                if (g_avrcp_cid) {
                    if (g_avrcp_playing) avrcp_controller_pause(g_avrcp_cid);
                    else avrcp_controller_play(g_avrcp_cid);
                }
                break;
            case CMD_NEXT:
                if (g_avrcp_cid) avrcp_controller_forward(g_avrcp_cid);
                break;
            case CMD_PREV:
                if (g_avrcp_cid) avrcp_controller_backward(g_avrcp_cid);
                break;
            case CMD_CONNECT:
                if (!g_a2dp_connected && g_has_last_peer) {
                    printf("A2DP Sink: Manual connect to %s...\n", bd_addr_to_str(g_last_peer_addr));
                    a2dp_sink_establish_stream(g_last_peer_addr, &g_a2dp_cid);
                }
                break;
            case CMD_DISCONNECT:
                if (g_a2dp_connected && g_a2dp_cid) {
                    a2dp_sink_disconnect(g_a2dp_cid);
                }
                break;
            default:
                break;
        }
    }
    btstack_run_loop_set_timer(ts, 100);
    btstack_run_loop_add_timer(ts);
}

static void get_last_device_file_path(char *out, size_t cap) {
    char exe[MAX_PATH];
    DWORD len = GetModuleFileNameA(NULL, exe, sizeof(exe));
    if (len > 0 && len < sizeof(exe)) {
        char *slash = strrchr(exe, '\\');
        if (!slash) slash = strrchr(exe, '/');
        if (slash) *slash = '\0';
        snprintf(out, cap, "%s\\last_bt_device.txt", exe);
    } else {
        snprintf(out, cap, "last_bt_device.txt");
    }
}

static void save_last_peer_addr(const bd_addr_t addr) {
    memcpy(g_last_peer_addr, addr, sizeof(bd_addr_t));
    g_has_last_peer = 1;
    char path[MAX_PATH];
    get_last_device_file_path(path, sizeof(path));
    FILE *f = fopen(path, "w");
    if (f) {
        fprintf(f, "%s\n", bd_addr_to_str(addr));
        fclose(f);
    }
}

static void load_last_peer_addr(void) {
    char path[MAX_PATH];
    get_last_device_file_path(path, sizeof(path));
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[64];
    if (fgets(line, sizeof(line), f)) {
        if (sscanf_bd_addr(line, g_last_peer_addr)) {
            g_has_last_peer = 1;
        }
    }
    fclose(f);
}

static void reconnect_timer_handler(btstack_timer_source_t *ts) {
    (void)ts;
    if (g_a2dp_connected || !g_has_last_peer) return;
    printf("A2DP Sink: Auto-connecting to %s...\n", bd_addr_to_str(g_last_peer_addr));
    a2dp_sink_establish_stream(g_last_peer_addr, &g_a2dp_cid);
}

static void schedule_a2dp_connect(uint32_t delay_ms) {
    if (!g_has_last_peer || g_a2dp_connected) return;
    btstack_run_loop_remove_timer(&g_reconnect_timer);
    btstack_run_loop_set_timer_handler(&g_reconnect_timer, &reconnect_timer_handler);
    btstack_run_loop_set_timer(&g_reconnect_timer, delay_ms);
    btstack_run_loop_add_timer(&g_reconnect_timer);
}

static const char *ldac_cm_str(int cm) {
    switch (cm) {
        case LDACBT_CHANNEL_MODE_MONO:         return "Mono";
        case LDACBT_CHANNEL_MODE_DUAL_CHANNEL: return "Dual";
        case LDACBT_CHANNEL_MODE_STEREO:       return "Stereo";
        default:                               return "Unknown";
    }
}

static void handle_sbc_pcm(int16_t *data, int num_frames, int num_channels, int sample_rate, void *context) {
    (void)num_channels;
    (void)sample_rate;
    (void)context;
    wasapi_out_write_s16le(data, (size_t)num_frames);
}

static void handle_l2cap_media_data_packet(uint8_t seid, uint8_t *packet, uint16_t size) {
    if (seid == g_ldac_seid) {
        /* 12-byte RTP header + CSRCs + 1-byte LDAC media payload header */
        if (!g_ldac_handle || size <= 13) return;
        uint16_t offset = (uint16_t)(12 + (packet[0] & 0x0F) * 4 + 1);
        if (offset >= size) return;

        unsigned char *ptr = packet + offset;
        int remaining = (int)(size - offset);
        while (remaining > 0) {
            int used_bytes = 0;
            int wrote_bytes = 0;
            int err = ldacBT_decode(g_ldac_handle, ptr, (unsigned char *)g_ldac_pcm_buf,
                                    LDACBT_SMPL_FMT_F32, remaining,
                                    &used_bytes, &wrote_bytes);
            if (err != 0 || used_bytes <= 0) break;
            if (wrote_bytes > 0) {
                size_t frames = (size_t)wrote_bytes / (sizeof(float) * (size_t)g_ldac_channels);
                if (frames > 0 && g_ldac_sample_rate > 0) {
                    uint32_t kbps = (uint32_t)(((uint64_t)(unsigned int)used_bytes * 8ULL * (uint64_t)g_ldac_sample_rate + ((uint64_t)frames * 500ULL)) / ((uint64_t)frames * 1000ULL));
                    if (kbps != g_ldac_last_bitrate) {
                        g_ldac_last_bitrate = kbps;
                        printf("BT_STATUS: CODEC LDAC %u kbps | %u Hz | %s\n",
                               (unsigned int)kbps,
                               (unsigned int)g_ldac_sample_rate,
                               ldac_cm_str(g_ldac_channel_mode));
                    }
                }
                wasapi_out_write_f32(g_ldac_pcm_buf, frames, g_ldac_channels);
            }
            ptr += used_bytes;
            remaining -= used_bytes;
        }
        return;
    }

    if (seid == g_aptxhd_seid) {
        /* aptX HD uses a standard 12-byte RTP header before the encoded payload */
        if (!g_aptx_ctx || size <= 12) return;
        size_t written = 0;
        aptx_decode(g_aptx_ctx, packet + 12, (size_t)(size - 12),
                    g_pcm24_buf, sizeof(g_pcm24_buf), &written);
        if (written > 0) {
            wasapi_out_write_s24le(g_pcm24_buf, written);
        }
        return;
    }

    if (seid == g_aptx_seid) {
        /* Classic aptX has NO RTP header; raw frames start at byte 0 */
        if (!g_aptx_ctx || size == 0) return;
        size_t written = 0;
        aptx_decode(g_aptx_ctx, packet, (size_t)size,
                    g_pcm24_buf, sizeof(g_pcm24_buf), &written);
        if (written > 0) {
            wasapi_out_write_s24le(g_pcm24_buf, written);
        }
        return;
    }

    if (seid == g_sbc_seid) {
        if (size <= 13) return;
        uint16_t offset = (uint16_t)(12 + (packet[0] & 0x0F) * 4 + 1);
        if (offset >= size) return;
        btstack_sbc_decoder_process_data(&g_sbc_state, 0, packet + offset, (uint16_t)(size - offset));
    }
}

static void avrcp_packet_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size) {
    (void)channel;
    (void)size;
    if (packet_type != HCI_EVENT_PACKET) return;
    if (hci_event_packet_get_type(packet) != HCI_EVENT_AVRCP_META) return;

    uint8_t subevent = packet[2];
    switch (subevent) {
        case AVRCP_SUBEVENT_CONNECTION_ESTABLISHED: {
            uint8_t status = avrcp_subevent_connection_established_get_status(packet);
            if (status == ERROR_CODE_SUCCESS) {
                g_avrcp_cid = avrcp_subevent_connection_established_get_avrcp_cid(packet);
                avrcp_target_support_event(g_avrcp_cid, AVRCP_NOTIFICATION_EVENT_VOLUME_CHANGED);
                avrcp_target_volume_changed(g_avrcp_cid, 100);
                avrcp_controller_enable_notification(g_avrcp_cid, AVRCP_NOTIFICATION_EVENT_PLAYBACK_STATUS_CHANGED);
                avrcp_controller_enable_notification(g_avrcp_cid, AVRCP_NOTIFICATION_EVENT_TRACK_CHANGED);
                avrcp_controller_get_now_playing_info(g_avrcp_cid);
                printf("AVRCP connected (cid=0x%04x, Absolute Volume enabled)\n", g_avrcp_cid);
            }
            break;
        }
        case AVRCP_SUBEVENT_CONNECTION_RELEASED:
            g_avrcp_cid = 0;
            g_avrcp_playing = 0;
            g_track_title[0] = '\0';
            g_track_artist[0] = '\0';
            emit_track_status();
            break;
        case AVRCP_SUBEVENT_NOTIFICATION_TRACK_CHANGED:
            g_track_title[0] = '\0';
            g_track_artist[0] = '\0';
            if (g_avrcp_cid) {
                avrcp_controller_get_now_playing_info(g_avrcp_cid);
            }
            break;
        case AVRCP_SUBEVENT_NOW_PLAYING_TITLE_INFO: {
            uint8_t len = avrcp_subevent_now_playing_title_info_get_value_len(packet);
            if (len > 0) {
                if (len >= sizeof(g_track_title)) len = (uint8_t)(sizeof(g_track_title) - 1);
                memcpy(g_track_title, avrcp_subevent_now_playing_title_info_get_value(packet), len);
                g_track_title[len] = '\0';
                emit_track_status();
            }
            break;
        }
        case AVRCP_SUBEVENT_NOW_PLAYING_ARTIST_INFO: {
            uint8_t len = avrcp_subevent_now_playing_artist_info_get_value_len(packet);
            if (len > 0) {
                if (len >= sizeof(g_track_artist)) len = (uint8_t)(sizeof(g_track_artist) - 1);
                memcpy(g_track_artist, avrcp_subevent_now_playing_artist_info_get_value(packet), len);
                g_track_artist[len] = '\0';
                emit_track_status();
            }
            break;
        }
        case AVRCP_SUBEVENT_NOTIFICATION_PLAYBACK_STATUS_CHANGED: {
            uint8_t pb = avrcp_subevent_notification_playback_status_changed_get_play_status(packet);
            g_avrcp_playing = (pb == AVRCP_PLAYBACK_STATUS_PLAYING) ? 1 : 0;
            printf("BT_STATUS: PLAYSTATE %s\n", g_avrcp_playing ? "Playing" : "Paused");
            break;
        }
        case AVRCP_SUBEVENT_NOTIFICATION_VOLUME_CHANGED: {
            uint8_t vol = avrcp_subevent_notification_volume_changed_get_absolute_volume(packet);
            if (vol > 127) vol = 127;
            if (g_avrcp_cid) {
                avrcp_target_volume_changed(g_avrcp_cid, vol);
            }
            printf("BT_STATUS: VOL %u\n", (unsigned int)vol);
            break;
        }
        default:
            break;
    }
}

static uint32_t parse_ldac_sample_rate(uint8_t freq_byte) {
    if (freq_byte & 0x04) return 96000;
    if (freq_byte & 0x08) return 88200;
    if (freq_byte & 0x10) return 48000;
    return 44100;
}

static void a2dp_packet_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size) {
    (void)channel;
    (void)size;
    if (packet_type != HCI_EVENT_PACKET) return;
    if (hci_event_packet_get_type(packet) != HCI_EVENT_A2DP_META) return;

    uint8_t subevent = hci_event_a2dp_meta_get_subevent_code(packet);
    switch (subevent) {
        case A2DP_SUBEVENT_SIGNALING_CONNECTION_ESTABLISHED: {
            uint8_t status = a2dp_subevent_signaling_connection_established_get_status(packet);
            if (status == ERROR_CODE_SUCCESS) {
                bd_addr_t addr;
                a2dp_subevent_signaling_connection_established_get_bd_addr(packet, addr);
                g_a2dp_cid = a2dp_subevent_signaling_connection_established_get_a2dp_cid(packet);
                g_a2dp_connected = 1;
                btstack_run_loop_remove_timer(&g_reconnect_timer);
                save_last_peer_addr(addr);
                printf("BT_STATUS: CONNECTED %s\n", bd_addr_to_str(addr));
            }
            break;
        }
        case A2DP_SUBEVENT_SIGNALING_CONNECTION_RELEASED:
            g_a2dp_connected = 0;
            g_a2dp_cid = 0;
            g_ldac_last_bitrate = 0;
            wasapi_out_reset();
            gap_connectable_control(1);
            gap_discoverable_control(1);
            printf("BT_STATUS: DISCONNECTED\n");
            break;
        case A2DP_SUBEVENT_SIGNALING_MEDIA_CODEC_OTHER_CONFIGURATION: {
            uint8_t seid = a2dp_subevent_signaling_media_codec_other_configuration_get_local_seid(packet);

            if (seid == g_ldac_seid) {
                uint32_t sr = parse_ldac_sample_rate(ldac_config[6]);
                int cm = ldac_config[7] & 0x07;
                if (cm == 0) cm = LDACBT_CHANNEL_MODE_STEREO;
                g_ldac_channels = (cm == LDACBT_CHANNEL_MODE_MONO) ? 1 : 2;
                g_ldac_channel_mode = cm;
                g_ldac_sample_rate = sr;
                g_ldac_last_bitrate = 0;

                if (g_ldac_handle) {
                    ldacBT_close_handle(g_ldac_handle);
                    ldacBT_free_handle(g_ldac_handle);
                    g_ldac_handle = NULL;
                }
                g_ldac_handle = ldacBT_get_handle();
                if (!g_ldac_handle || ldacBT_init_handle_decode(g_ldac_handle, cm, (int)sr, 0, 0, 0) != 0) {
                    printf("A2DP Sink: Failed to initialize LDAC decoder (sr=%u, cm=0x%02x)\n", sr, cm);
                    break;
                }
                printf("BT_STATUS: CODEC LDAC | %u Hz | %s\n", sr, ldac_cm_str(cm));
                wasapi_out_init(sr);
                break;
            }

            int is_hd = (seid == g_aptxhd_seid) ? 1 : 0;
            uint8_t freq_byte = is_hd ? aptxhd_config[6] : aptx_config[6];
            uint32_t sr = (freq_byte & 0x10) ? 48000 : 44100;
            uint32_t kbps = is_hd ? (sr == 48000 ? 576 : 529) : (sr == 48000 ? 352 : 323);

            if (g_aptx_ctx) {
                aptx_finish(g_aptx_ctx);
            }
            g_aptx_ctx = aptx_init(is_hd);
            printf("BT_STATUS: CODEC %s %u kbps | %u Hz | Stereo\n",
                   is_hd ? "aptX HD" : "aptX", kbps, sr);
            wasapi_out_init(sr);
            break;
        }
        case A2DP_SUBEVENT_SIGNALING_MEDIA_CODEC_SBC_CONFIGURATION: {
            uint32_t sr = a2dp_subevent_signaling_media_codec_sbc_configuration_get_sampling_frequency(packet);
            printf("BT_STATUS: CODEC SBC | %u Hz | Stereo\n", sr);
            btstack_sbc_decoder_init(&g_sbc_state, SBC_MODE_STANDARD, handle_sbc_pcm, NULL);
            wasapi_out_init(sr);
            break;
        }
        case A2DP_SUBEVENT_STREAM_STARTED:
            /* Disable Sniff Mode during active playback for max LDAC 660-990 kbps stability */
            gap_set_default_link_policy_settings(LM_LINK_POLICY_ENABLE_ROLE_SWITCH);
            g_avrcp_playing = 1;
            printf("BT_STATUS: STREAMING\n");
            g_ldac_last_bitrate = 0;
            wasapi_out_reset();
            break;
        case A2DP_SUBEVENT_STREAM_SUSPENDED:
            /* Re-enable Sniff Mode on pause to save phone battery */
            gap_set_default_link_policy_settings(LM_LINK_POLICY_ENABLE_ROLE_SWITCH | LM_LINK_POLICY_ENABLE_SNIFF_MODE);
            g_avrcp_playing = 0;
            printf("BT_STATUS: PAUSED\n");
            wasapi_out_reset();
            break;
        case A2DP_SUBEVENT_STREAM_RELEASED:
            gap_set_default_link_policy_settings(LM_LINK_POLICY_ENABLE_ROLE_SWITCH | LM_LINK_POLICY_ENABLE_SNIFF_MODE);
            g_avrcp_playing = 0;
            printf("BT_STATUS: PAUSED\n");
            g_ldac_last_bitrate = 0;
            wasapi_out_reset();
            break;
        default:
            break;
    }
}

static void hci_packet_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size) {
    (void)channel;
    (void)size;
    if (packet_type != HCI_EVENT_PACKET) return;

    bd_addr_t addr;
    switch (hci_event_packet_get_type(packet)) {
        case BTSTACK_EVENT_STATE:
            if (btstack_event_state_get_state(packet) == HCI_STATE_WORKING) {
                gap_local_bd_addr(addr);
                printf("BT_STATUS: READY %s\n", bd_addr_to_str(addr));
                if (g_auto_connect && g_has_last_peer) {
                    schedule_a2dp_connect(1200);
                }
            }
            break;
        case HCI_EVENT_SIMPLE_PAIRING_COMPLETE:
            hci_event_simple_pairing_complete_get_bd_addr(packet, addr);
            printf("SSP Pairing Complete with %s (status 0x%02x)\n",
                   bd_addr_to_str(addr),
                   hci_event_simple_pairing_complete_get_status(packet));
            break;
        case HCI_EVENT_LINK_KEY_NOTIFICATION:
            reverse_bd_addr(&packet[2], addr);
            save_last_peer_addr(addr);
            printf("Link key saved for %s\n", bd_addr_to_str(addr));
            /* Proactively open A2DP stream 1.5s after bonding so Android connects cleanly without toggling BT */
            schedule_a2dp_connect(1500);
            break;
        case HCI_EVENT_ENCRYPTION_CHANGE:
            printf("Link encryption changed (status 0x%02x, enabled %u)\n",
                   hci_event_encryption_change_get_status(packet),
                   hci_event_encryption_change_get_encryption_enabled(packet));
            break;
        case HCI_EVENT_PIN_CODE_REQUEST:
            hci_event_pin_code_request_get_bd_addr(packet, addr);
            printf("PIN code request from %s - replying with 0000\n", bd_addr_to_str(addr));
            gap_pin_code_response(addr, "0000");
            break;
        default:
            break;
    }
}

int btstack_main(int argc, const char *argv[]) {
    setvbuf(stdout, NULL, _IONBF, 0);

    int enable_hci_log = 0;
    const char *fw_dir = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--list") == 0 || strcmp(argv[i], "-l") == 0) {
            wasapi_out_list_devices();
            exit(0);
        } else if ((strcmp(argv[i], "--device") == 0 || strcmp(argv[i], "-d") == 0) && i + 1 < argc) {
            wasapi_out_set_device(argv[++i]);
        } else if ((strcmp(argv[i], "--buffer") == 0 || strcmp(argv[i], "-b") == 0) && i + 1 < argc) {
            wasapi_out_set_buffer_ms((uint32_t)atoi(argv[++i]));
        } else if (strcmp(argv[i], "--exclusive") == 0 || strcmp(argv[i], "-e") == 0) {
            wasapi_out_set_exclusive(1);
        } else if (strcmp(argv[i], "--pipe") == 0 && i + 1 < argc) {
            wasapi_out_set_pipe(argv[++i]);
        } else if (strcmp(argv[i], "--fw-dir") == 0 && i + 1 < argc) {
            fw_dir = argv[++i];
        } else if (strcmp(argv[i], "--log") == 0) {
            enable_hci_log = 1;
        } else if (strcmp(argv[i], "--no-autoconnect") == 0) {
            g_auto_connect = 0;
        }
    }

    /* Disable BTstack hci_dump.pklg packet logging unless explicitly requested via --log */
    if (!enable_hci_log) {
        hci_dump_init(NULL);
    }

    /* Load saved peer BD_ADDR for auto-reconnect */
    load_last_peer_addr();

    /* Run pre-boot Intel AX211 firmware check/loader BEFORE BTstack opens WinUSB */
    intel_fw_loader_run(fw_dir);

    l2cap_init();
    sdp_init();
#ifdef ENABLE_BLE
    /* LE Security Manager: needed for cross-transport key derivation after BR/EDR pairing */
    sm_init();
#endif
    a2dp_sink_init();
    avrcp_init();
    avrcp_controller_init();
    avrcp_target_init();

    a2dp_sink_register_packet_handler(&a2dp_packet_handler);
    a2dp_sink_register_media_handler(&handle_l2cap_media_data_packet);
    avrcp_register_packet_handler(&avrcp_packet_handler);
    avrcp_controller_register_packet_handler(&avrcp_packet_handler);
    avrcp_target_register_packet_handler(&avrcp_packet_handler);

    /* Register in priority order: LDAC -> aptX HD -> aptX Classic -> SBC */
    avdtp_stream_endpoint_t *ep_ldac = a2dp_sink_create_stream_endpoint(
        AVDTP_AUDIO, AVDTP_CODEC_NON_A2DP,
        ldac_capabilities, sizeof(ldac_capabilities),
        ldac_config, sizeof(ldac_config));
    g_ldac_seid = avdtp_local_seid(ep_ldac);

    avdtp_stream_endpoint_t *ep_hd = a2dp_sink_create_stream_endpoint(
        AVDTP_AUDIO, AVDTP_CODEC_NON_A2DP,
        aptxhd_capabilities, sizeof(aptxhd_capabilities),
        aptxhd_config, sizeof(aptxhd_config));
    g_aptxhd_seid = avdtp_local_seid(ep_hd);

    avdtp_stream_endpoint_t *ep_aptx = a2dp_sink_create_stream_endpoint(
        AVDTP_AUDIO, AVDTP_CODEC_NON_A2DP,
        aptx_capabilities, sizeof(aptx_capabilities),
        aptx_config, sizeof(aptx_config));
    g_aptx_seid = avdtp_local_seid(ep_aptx);

    avdtp_stream_endpoint_t *ep_sbc = a2dp_sink_create_stream_endpoint(
        AVDTP_AUDIO, AVDTP_CODEC_SBC,
        sbc_capabilities, sizeof(sbc_capabilities),
        sbc_config, sizeof(sbc_config));
    g_sbc_seid = avdtp_local_seid(ep_sbc);

    memset(sdp_a2dp_sink_service_buffer, 0, sizeof(sdp_a2dp_sink_service_buffer));
    a2dp_sink_create_sdp_record(sdp_a2dp_sink_service_buffer,
                                sdp_create_service_record_handle(),
                                1 /* Headphone */, "Cutlat A2DP Sink", "Cutlat");
    sdp_register_service(sdp_a2dp_sink_service_buffer);

    memset(sdp_avrcp_controller_service_buffer, 0, sizeof(sdp_avrcp_controller_service_buffer));
    avrcp_controller_create_sdp_record(sdp_avrcp_controller_service_buffer,
                                       sdp_create_service_record_handle(),
                                       1 /* Category 1: Player/Recorder */, "Cutlat AVRCP CT", "Cutlat");
    sdp_register_service(sdp_avrcp_controller_service_buffer);

    memset(sdp_avrcp_target_service_buffer, 0, sizeof(sdp_avrcp_target_service_buffer));
    avrcp_target_create_sdp_record(sdp_avrcp_target_service_buffer,
                                   sdp_create_service_record_handle(),
                                   2 /* Category 2: Monitor/Amplifier */, "Cutlat AVRCP TG", "Cutlat");
    sdp_register_service(sdp_avrcp_target_service_buffer);

    hci_event_cb.callback = &hci_packet_handler;
    hci_add_event_handler(&hci_event_cb);

    gap_set_local_name("Cutlat LDAC Sink");
    gap_set_bondable_mode(1);
    gap_ssp_set_io_capability(SSP_IO_CAPABILITY_NO_INPUT_NO_OUTPUT);
    gap_ssp_set_auto_accept(1);
    gap_connectable_control(1);
    gap_discoverable_control(1);
    gap_set_page_scan_type(PAGE_SCAN_MODE_INTERLACED);
    gap_set_class_of_device(0x240418);
    gap_set_default_link_policy_settings(LM_LINK_POLICY_ENABLE_ROLE_SWITCH | LM_LINK_POLICY_ENABLE_SNIFF_MODE);
    gap_set_allow_role_switch(true);

    /* Start stdin command reader & 100 ms BTstack poll timer for Cutlat media/connect controls */
    CreateThread(NULL, 0, stdin_cmd_thread_proc, NULL, 0, NULL);
    btstack_run_loop_set_timer_handler(&g_cmd_poll_timer, &cmd_poll_timer_handler);
    btstack_run_loop_set_timer(&g_cmd_poll_timer, 100);
    btstack_run_loop_add_timer(&g_cmd_poll_timer);

    hci_power_control(HCI_POWER_ON);
    return 0;
}
