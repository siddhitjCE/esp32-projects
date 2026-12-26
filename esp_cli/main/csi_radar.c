#include "csi_radar.h"

#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "argtable3/argtable3.h"
#include "esp_console.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/ip_addr.h"
#include "ping/ping_sock.h"
#include "wifi_cli.h"

static const char *TAG = "csi_radar";

#define CSI_MAX_SUB          64
#define CSI_SAMPLE_HZ        20
#define CSI_TICK_MS          (1000 / CSI_SAMPLE_HZ)
#define CSI_CADENCE_LEN      120  /* 6 seconds at 20 Hz for motion rhythm/cadence */
#define CSI_IDLE_TIMEOUT_US  (25000000LL)

typedef struct {
    float amp[CSI_MAX_SUB];
    uint8_t n_sub;
    int8_t rssi;
} csi_frame_t;

typedef enum {
    MOTION_STILL = 0,
    MOTION_SUBTLE,
    MOTION_RHYTHMIC,
    MOTION_ACTIVE,
} motion_pattern_t;

static QueueHandle_t s_csi_queue;
static TaskHandle_t s_radar_task;
static httpd_handle_t s_httpd;
static esp_ping_handle_t s_probe_ping;
static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;

static uint8_t s_ap_bssid[6];
static uint32_t s_gw_ip_be;
static uint32_t s_sta_ip_be;

static volatile bool s_sensing_active;
static volatile bool s_cli_watching;
static volatile int64_t s_last_viewer_us;
static volatile uint32_t s_pkt_counter;

/* Static DSP buffers (off task stack) */
static float s_baseline[CSI_MAX_SUB];
static float s_prev_amp[CSI_MAX_SUB];
static float s_avg_amp[CSI_MAX_SUB];
static float s_cadence_buf[CSI_CADENCE_LEN];
static float s_cadence_ord[CSI_CADENCE_LEN];

/* Shared live telemetry snapshot protected by s_state_mux */
static uint8_t s_diff_u8[CSI_MAX_SUB];
static uint8_t s_amp_u8[CSI_MAX_SUB];
static uint8_t s_last_nsub;
static float s_motion_score;  /* 0..100 composite motion intensity */
static float s_fast_score;    /* 0..100 rapid/gesture motion (> ~1.5 Hz) */
static float s_slow_score;    /* 0..100 slower body/posture shift */
static float s_peak_score;    /* decaying recent peak */
static float s_cadence_hz;    /* dominant repetition Hz (0 if non-rhythmic) */
static float s_cadence_conf;  /* 0..1 */
static int s_pkt_rate;
static int s_rssi;
static uint32_t s_seq_id;
static motion_pattern_t s_pattern;

static const char *pattern_to_str(motion_pattern_t pat)
{
    switch (pat) {
    case MOTION_SUBTLE:   return "SUBTLE";
    case MOTION_RHYTHMIC: return "RHYTHMIC";
    case MOTION_ACTIVE:   return "ACTIVE";
    default:              return "STILL";
    }
}

static void csi_rx_cb(void *ctx, wifi_csi_info_t *info)
{
    (void)ctx;
    if (!s_sensing_active || info == NULL || info->buf == NULL || info->len < 16) {
        return;
    }
    if (memcmp(info->mac, s_ap_bssid, 6) != 0) {
        return;
    }

    int start_pair = info->first_word_invalid ? 2 : 0;
    int total_pairs = info->len / 2;
    if (total_pairs > CSI_MAX_SUB) {
        total_pairs = CSI_MAX_SUB;
    }

    csi_frame_t frame = {0};
    frame.rssi = info->rx_ctrl.rssi;

    float sum_sq = 0.0f;
    uint8_t out_i = 0;
    for (int i = start_pair; i < total_pairs && out_i < CSI_MAX_SUB; i++) {
        if (i == 0) {
            continue; /* Skip DC subcarrier */
        }
        float im = (float)info->buf[2 * i];
        float re = (float)info->buf[2 * i + 1];
        float mag = sqrtf(im * im + re * re);
        if (mag < 1.0f) {
            continue; /* Skip guard/null subcarriers */
        }
        frame.amp[out_i++] = mag;
        sum_sq += mag * mag;
    }

    if (out_i < 8 || sum_sq < 1e-3f) {
        return;
    }

    /* L2-normalize per packet to cancel Wi-Fi AGC gain fluctuations. */
    float inv_norm = 1.0f / sqrtf(sum_sq);
    for (uint8_t i = 0; i < out_i; i++) {
        frame.amp[i] *= inv_norm;
    }
    frame.n_sub = out_i;

    s_pkt_counter++;
    if (s_csi_queue != NULL) {
        xQueueSend(s_csi_queue, &frame, 0);
    }
}

static void start_probe_ping(void)
{
    if (s_probe_ping != NULL || s_gw_ip_be == 0) {
        return;
    }

    esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
    cfg.count = ESP_PING_COUNT_INFINITE;
    cfg.interval_ms = 40; /* 25 Hz probe traffic from hotspot */
    cfg.timeout_ms = 30;
    cfg.data_size = 8;
    cfg.task_prio = 2;
    IP_SET_TYPE_VAL(cfg.target_addr, IPADDR_TYPE_V4);
    ip_2_ip4(&cfg.target_addr)->addr = s_gw_ip_be;

    esp_ping_callbacks_t cbs = {0};
    if (esp_ping_new_session(&cfg, &cbs, &s_probe_ping) == ESP_OK) {
        esp_ping_start(s_probe_ping);
    } else {
        s_probe_ping = NULL;
    }
}

static void stop_probe_ping(void)
{
    if (s_probe_ping != NULL) {
        esp_ping_stop(s_probe_ping);
        esp_ping_delete_session(s_probe_ping);
        s_probe_ping = NULL;
    }
}

static void start_sensing(void)
{
    if (s_sensing_active) {
        return;
    }
    if (!wifi_cli_get_link_info(s_ap_bssid, &s_gw_ip_be, &s_sta_ip_be)) {
        return;
    }

    esp_wifi_set_ps(WIFI_PS_NONE);

    wifi_csi_config_t csi_cfg = {
        .lltf_en = true,
        .htltf_en = true,
        .stbc_htltf2_en = false,
        .ltf_merge_en = true,
        .channel_filter_en = true,
        .manu_scale = false,
        .shift = 0,
        .dump_ack_en = false,
    };
    ESP_ERROR_CHECK(esp_wifi_set_csi_config(&csi_cfg));
    ESP_ERROR_CHECK(esp_wifi_set_csi_rx_cb(&csi_rx_cb, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_csi(true));

    s_pkt_counter = 0;
    s_sensing_active = true;
    start_probe_ping();
    ESP_LOGI(TAG, "CSI motion radar started");
}

static void stop_sensing(void)
{
    if (!s_sensing_active) {
        return;
    }
    s_sensing_active = false;
    stop_probe_ping();
    esp_wifi_set_csi(false);
    esp_wifi_set_csi_rx_cb(NULL, NULL);
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    if (s_csi_queue != NULL) {
        xQueueReset(s_csi_queue);
    }
    ESP_LOGI(TAG, "CSI motion radar paused");
}

static void estimate_cadence(uint16_t head, float *out_hz, float *out_conf)
{
    /* Autocorrelation over last 6 s (lags 4..50 => 5.0..0.4 Hz) to spot rhythmic motions. */
    float mean = 0.0f;
    for (int i = 0; i < CSI_CADENCE_LEN; i++) {
        s_cadence_ord[i] = s_cadence_buf[(head + i) % CSI_CADENCE_LEN];
        mean += s_cadence_ord[i];
    }
    mean /= (float)CSI_CADENCE_LEN;

    float r0 = 0.0f;
    for (int i = 0; i < CSI_CADENCE_LEN; i++) {
        s_cadence_ord[i] -= mean;
        r0 += s_cadence_ord[i] * s_cadence_ord[i];
    }
    if (r0 < 1.0f) {
        *out_hz = 0.0f;
        *out_conf = 0.0f;
        return;
    }

    const int min_lag = 4;  /* 5.0 Hz */
    const int max_lag = 50; /* 0.4 Hz */
    float corr[52] = {0};

    for (int lag = min_lag - 1; lag <= max_lag + 1; lag++) {
        float sum = 0.0f;
        int n = CSI_CADENCE_LEN - lag;
        for (int i = 0; i < n; i++) {
            sum += s_cadence_ord[i] * s_cadence_ord[i + lag];
        }
        corr[lag] = (sum * (float)CSI_CADENCE_LEN) / ((float)n * r0);
    }

    int best_lag = 0;
    float best_val = -1.0f;
    for (int lag = min_lag; lag <= max_lag; lag++) {
        if (corr[lag] > corr[lag - 1] && corr[lag] >= corr[lag + 1] && corr[lag] > best_val) {
            best_val = corr[lag];
            best_lag = lag;
        }
    }

    if (best_lag == 0 || best_val <= 0.0f) {
        *out_hz = 0.0f;
        *out_conf = 0.0f;
        return;
    }

    *out_hz = (float)CSI_SAMPLE_HZ / (float)best_lag;
    *out_conf = (best_val > 1.0f) ? 1.0f : best_val;
}

static uint8_t clamp_u8(float v)
{
    if (v <= 0.0f) return 0;
    if (v >= 255.0f) return 255;
    return (uint8_t)v;
}

static float clamp_100(float v)
{
    if (v <= 0.0f) return 0.0f;
    if (v >= 100.0f) return 100.0f;
    return v;
}

static void radar_task(void *arg)
{
    (void)arg;

    bool base_init = false;
    uint8_t active_nsub = 0;
    uint16_t cad_head = 0;

    float slow_ema = 0.0f;
    float fast_ema = 0.0f;
    float noise_floor = 6.0f;
    float peak_hold = 0.0f;

    uint32_t tick_count = 0;
    uint32_t last_pkt_count = 0;
    int warmup_ticks = 0;
    int cur_pkt_rate = 0;
    int cur_rssi = 0;
    float cur_cad_hz = 0.0f;
    float cur_cad_conf = 0.0f;

    TickType_t last_wake = xTaskGetTickCount();

    while (1) {
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(CSI_TICK_MS));

        if (s_sensing_active && !s_cli_watching) {
            if ((esp_timer_get_time() - s_last_viewer_us) > CSI_IDLE_TIMEOUT_US) {
                stop_sensing();
            }
        }

        if (!s_sensing_active) {
            base_init = false;
            slow_ema = fast_ema = 0.0f;
            noise_floor = 6.0f;
            peak_hold = 0.0f;
            cur_pkt_rate = 0;
            cur_cad_hz = cur_cad_conf = 0.0f;
            warmup_ticks = 0;
            last_pkt_count = s_pkt_counter;
            memset(s_cadence_buf, 0, sizeof(s_cadence_buf));
            continue;
        }

        memset(s_avg_amp, 0, sizeof(s_avg_amp));
        uint8_t frame_nsub = 0;
        int frames_used = 0;
        csi_frame_t frame;

        while (xQueueReceive(s_csi_queue, &frame, 0) == pdTRUE) {
            cur_rssi = frame.rssi;
            if (frame_nsub == 0) {
                frame_nsub = frame.n_sub;
            }
            if (frame.n_sub == frame_nsub) {
                for (uint8_t i = 0; i < frame_nsub; i++) {
                    s_avg_amp[i] += frame.amp[i];
                }
                frames_used++;
            }
        }

        tick_count++;
        if (tick_count % 10 == 0) {
            uint32_t total_pkts = s_pkt_counter;
            cur_pkt_rate = (int)((total_pkts - last_pkt_count) * 2U);
            last_pkt_count = total_pkts;
        }

        uint8_t diff_u8[CSI_MAX_SUB] = {0};
        uint8_t amp_u8[CSI_MAX_SUB] = {0};
        float inst_slow = 0.0f;
        float inst_fast = 0.0f;

        if (frames_used > 0 && frame_nsub >= 8) {
            float inv_n = 1.0f / (float)frames_used;
            for (uint8_t i = 0; i < frame_nsub; i++) {
                s_avg_amp[i] *= inv_n;
                amp_u8[i] = clamp_u8(s_avg_amp[i] * 600.0f);
            }

            if (!base_init || frame_nsub != active_nsub) {
                memcpy(s_baseline, s_avg_amp, sizeof(float) * frame_nsub);
                memcpy(s_prev_amp, s_avg_amp, sizeof(float) * frame_nsub);
                active_nsub = frame_nsub;
                base_init = true;
                warmup_ticks = 20; /* 1 s baseline settle */
            } else {
                float slow_sq = 0.0f;
                float fast_sq = 0.0f;
                float alpha_base = (warmup_ticks > 0) ? 0.12f : 0.025f;

                for (uint8_t i = 0; i < active_nsub; i++) {
                    float dev = fabsf(s_avg_amp[i] - s_baseline[i]);
                    float delta = fabsf(s_avg_amp[i] - s_prev_amp[i]);

                    slow_sq += dev * dev;
                    fast_sq += delta * delta;

                    /* Combine baseline deviation + instantaneous delta for crisp waterfall contrast */
                    float heat = (0.65f * dev + 0.55f * delta) * 3200.0f;
                    diff_u8[i] = (warmup_ticks > 0) ? 0 : clamp_u8(heat);

                    s_baseline[i] = (1.0f - alpha_base) * s_baseline[i] + alpha_base * s_avg_amp[i];
                    s_prev_amp[i] = s_avg_amp[i];
                }

                inst_slow = sqrtf(slow_sq / (float)active_nsub) * 900.0f;
                inst_fast = sqrtf(fast_sq / (float)active_nsub) * 1100.0f;
            }
        }

        if (warmup_ticks > 0) {
            warmup_ticks--;
            inst_slow = 0.0f;
            inst_fast = 0.0f;
        }

        slow_ema = 0.72f * slow_ema + 0.28f * inst_slow;
        fast_ema = 0.55f * fast_ema + 0.45f * inst_fast;

        float raw_total = 0.55f * slow_ema + 0.45f * fast_ema;
        if (raw_total < noise_floor * 1.4f && tick_count > 25) {
            noise_floor = 0.99f * noise_floor + 0.01f * raw_total;
        }

        float net_motion = clamp_100((raw_total - noise_floor) * 1.6f);
        float net_fast = clamp_100((fast_ema - noise_floor * 0.75f) * 1.8f);
        float net_slow = clamp_100((slow_ema - noise_floor * 0.75f) * 1.6f);

        if (net_motion > peak_hold) {
            peak_hold = net_motion;
        } else {
            peak_hold *= 0.965f;
        }

        s_cadence_buf[cad_head] = net_motion;
        cad_head = (cad_head + 1) % CSI_CADENCE_LEN;
        if (tick_count % 5 == 0) {
            estimate_cadence(cad_head, &cur_cad_hz, &cur_cad_conf);
        }

        motion_pattern_t pat = MOTION_STILL;
        if (net_motion >= 32.0f) {
            pat = (cur_cad_conf >= 0.42f && cur_cad_hz >= 0.45f) ? MOTION_RHYTHMIC : MOTION_ACTIVE;
        } else if (net_motion >= 9.0f) {
            pat = (cur_cad_conf >= 0.45f && cur_cad_hz >= 0.45f) ? MOTION_RHYTHMIC : MOTION_SUBTLE;
        }

        portENTER_CRITICAL(&s_state_mux);
        if (active_nsub > 0) {
            memcpy(s_diff_u8, diff_u8, active_nsub);
            memcpy(s_amp_u8, amp_u8, active_nsub);
            s_last_nsub = active_nsub;
        }
        s_motion_score = net_motion;
        s_fast_score = net_fast;
        s_slow_score = net_slow;
        s_peak_score = peak_hold;
        s_cadence_hz = cur_cad_hz;
        s_cadence_conf = cur_cad_conf;
        s_pkt_rate = cur_pkt_rate;
        s_rssi = cur_rssi;
        s_pattern = pat;
        s_seq_id++;
        portEXIT_CRITICAL(&s_state_mux);
    }
}

/* --- Embedded Motion Waterfall & Pattern Dashboard --- */

static const char INDEX_HTML[] =
"<!doctype html><html><head><meta charset=utf-8>"
"<meta name=viewport content='width=device-width,initial-scale=1'>"
"<title>ESP32 Wi-Fi Motion Map</title>"
"<style>"
"*{box-sizing:border-box}"
"body{margin:0;background:#080d16;color:#e6edf3;font-family:system-ui,-apple-system,sans-serif;padding:14px}"
".wrap{max-width:860px;margin:0 auto}"
".hdr{display:flex;flex-wrap:wrap;justify-content:space-between;align-items:center;gap:8px;margin-bottom:10px}"
"h1{font-size:1.15rem;margin:0}.sub{font-size:.82rem;color:#8b9bb0}"
".badge{padding:4px 12px;border-radius:999px;font-size:.8rem;font-weight:700;letter-spacing:.05em}"
".STILL{background:#182230;color:#8b9bb0}.SUBTLE{background:#143642;color:#38d9f5}"
".RHYTHMIC{background:#342147;color:#d68cff}.ACTIVE{background:#471820;color:#ff6b7b}"
".grid{display:grid;grid-template-columns:repeat(4,1fr);gap:8px;margin-bottom:10px}"
"@media(max-width:600px){.grid{grid-template-columns:repeat(2,1fr)}}"
".card{background:#101826;border:1px solid #1c293d;border-radius:10px;padding:10px}"
".lbl{font-size:.7rem;color:#8b9bb0;text-transform:uppercase;letter-spacing:.04em}"
".val{font-size:1.35rem;font-weight:700;margin-top:2px}"
".panel{background:#0d1420;border:1px solid #1c293d;border-radius:12px;padding:10px;margin-bottom:10px}"
".ptitle{display:flex;justify-content:space-between;align-items:center;font-size:.8rem;color:#9fb0c7;margin-bottom:6px}"
".controls{display:flex;gap:6px}"
"button{background:#172336;color:#d8e3f0;border:1px solid #283a54;border-radius:6px;padding:3px 9px;font-size:.75rem;cursor:pointer}"
"button:hover{background:#21314b}"
"canvas{width:100%;display:block;border-radius:8px;background:#070b12}"
".legend{display:flex;align-items:center;gap:6px;font-size:.72rem;color:#8b9bb0;margin-top:5px}"
".grad{flex:1;height:7px;border-radius:4px;background:linear-gradient(90deg,#080d1a,#0c3b66,#00a6a6,#ffd166,#ff4d4d,#ffffff)}"
".events{display:flex;flex-wrap:wrap;gap:6px;min-height:24px}"
".ev{font-size:.74rem;background:#141e2e;border:1px solid #23334a;border-radius:6px;padding:3px 8px;color:#cbd7e6}"
"</style></head><body><div class=wrap>"
"<div class=hdr><div><h1>ESP32 Wi-Fi Motion &amp; Pattern Radar</h1><div class=sub id=meta>Connecting...</div></div>"
"<span id=pat class='badge STILL'>STILL</span></div>"
"<div class=grid>"
"<div class=card><div class=lbl>Motion Intensity</div><div class=val id=mot>0</div></div>"
"<div class=card><div class=lbl>Fast (Gestures)</div><div class=val id=fast style='color:#ff6bd6'>0</div></div>"
"<div class=card><div class=lbl>Slow (Body)</div><div class=val id=slow style='color:#ffd166'>0</div></div>"
"<div class=card><div class=lbl>Pattern / Rhythm</div><div class=val id=cad>--</div></div>"
"</div>"
"<div class=panel>"
"<div class=ptitle><span>2D Motion Map: Time &times; 53 Wi-Fi Subcarriers (Multipath Waterfall)</span>"
"<div class=controls><button id=pauseBtn>Pause</button><button id=clrBtn>Clear</button></div></div>"
"<canvas id=wf width=780 height=220></canvas>"
"<div class=legend><span>Quiet</span><div class=grad></div><span>Intense Motion</span></div>"
"</div>"
"<div class=panel>"
"<div class=ptitle><span>Motion Energy Timeline (Cyan = Total, Pink = Fast Gestures, Amber = Slow Body)</span><span>0 &ndash; 100</span></div>"
"<canvas id=tl width=780 height=130></canvas>"
"</div>"
"<div class=panel>"
"<div class=ptitle><span>Live Subcarrier Disturbance Profile</span><span>Channel 11 Subcarriers</span></div>"
"<canvas id=sp width=780 height=75></canvas>"
"</div>"
"<div class=panel><div class=ptitle><span>Detected Motion Pattern Events</span><span>Recent</span></div>"
"<div class=events id=evs><span class=sub>Move near or between your AP/hotspot and ESP32 to see patterns...</span></div>"
"</div>"
"</div><script>"
"const MAX_COLS=160;"
"const wf=document.getElementById('wf'),wfc=wf.getContext('2d');"
"const tl=document.getElementById('tl'),tlc=tl.getContext('2d');"
"const sp=document.getElementById('sp'),spc=sp.getContext('2d');"
"let paused=false,lastSeq=-1,lastPat='STILL';"
"const cols=[],histTot=[],histFast=[],histSlow=[],evs=[];"
"document.getElementById('pauseBtn').onclick=e=>{paused=!paused;e.target.textContent=paused?'Resume':'Pause';};"
"document.getElementById('clrBtn').onclick=()=>{cols.length=0;histTot.length=0;histFast.length=0;histSlow.length=0;evs.length=0;drawAll([]);};"
"function heatRGB(v){"
" const t=Math.max(0,Math.min(1,v/190));"
" if(t<0.2){const u=t/0.2;return[8,13+u*46,26+u*76];}"
" if(t<0.45){const u=(t-0.2)/0.25;return[8-u*8,59+u*107,102+u*64];}"
" if(t<0.7){const u=(t-0.45)/0.25;return[u*255,166+u*43,166-u*64];}"
" if(t<0.9){const u=(t-0.7)/0.2;return[255,209-u*132,102-u*25];}"
" const u=(t-0.9)/0.1;return[255,77+u*178,77+u*178];"
"}"
"function drawWaterfall(){"
" const W=wf.width,H=wf.height;wfc.fillStyle='#070b12';wfc.fillRect(0,0,W,H);"
" if(!cols.length)return;"
" const cw=W/MAX_COLS,n=cols[0].length,rh=H/n;"
" for(let c=0;c<cols.length;c++){"
"  const x=W-(cols.length-c)*cw,arr=cols[c];"
"  for(let r=0;r<arr.length;r++){"
"   const[R,G,B]=heatRGB(arr[r]);"
"   wfc.fillStyle=`rgb(${R|0},${G|0},${B|0})`;"
"   wfc.fillRect(x,H-(r+1)*rh,Math.ceil(cw),Math.ceil(rh));"
"  }"
" }"
"}"
"function drawLine(arr,color,lw){"
" if(arr.length<2)return;const W=tl.width,H=tl.height;"
" tlc.strokeStyle=color;tlc.lineWidth=lw;tlc.beginPath();"
" for(let i=0;i<arr.length;i++){"
"  const x=W-(arr.length-1-i)*(W/(MAX_COLS-1));"
"  const y=H-4-(Math.min(100,arr[i])/100)*(H-10);"
"  i?tlc.lineTo(x,y):tlc.moveTo(x,y);"
" }tlc.stroke();"
"}"
"function drawTimeline(){"
" const W=tl.width,H=tl.height;tlc.fillStyle='#070b12';tlc.fillRect(0,0,W,H);"
" tlc.strokeStyle='#152030';tlc.lineWidth=1;"
" for(const y of [0.25,0.5,0.75]){tlc.beginPath();tlc.moveTo(0,H*y);tlc.lineTo(W,H*y);tlc.stroke();}"
" drawLine(histSlow,'#ffd166',1.6);"
" drawLine(histFast,'#ff6bd6',1.6);"
" drawLine(histTot,'#3ef0c8',2.4);"
"}"
"function drawSpec(diff){"
" const W=sp.width,H=sp.height;spc.fillStyle='#070b12';spc.fillRect(0,0,W,H);"
" if(!diff||!diff.length)return;const bw=W/diff.length;"
" for(let i=0;i<diff.length;i++){"
"  const[R,G,B]=heatRGB(diff[i]);"
"  spc.fillStyle=`rgb(${R|0},${G|0},${B|0})`;"
"  const h=(Math.min(255,diff[i])/255)*(H-6);"
"  spc.fillRect(i*bw,H-h,Math.max(1,bw-2),h);"
" }"
"}"
"function drawAll(diff){drawWaterfall();drawTimeline();drawSpec(diff);}"
"function addEvent(txt){"
" const now=new Date().toLocaleTimeString();"
" evs.unshift(`${now} &bull; ${txt}`);if(evs.length>8)evs.pop();"
" document.getElementById('evs').innerHTML=evs.map(e=>`<span class=ev>${e}</span>`).join('');"
"}"
"async function poll(){"
" if(paused)return;"
" try{const r=await fetch('/api/csi');const d=await r.json();"
"  if(d.seq===lastSeq)return;lastSeq=d.seq;"
"  const b=document.getElementById('pat');b.textContent=d.pat;b.className='badge '+d.pat;"
"  document.getElementById('mot').textContent=Math.round(d.mot)+' (pk '+Math.round(d.pk)+')';"
"  document.getElementById('fast').textContent=Math.round(d.fast);"
"  document.getElementById('slow').textContent=Math.round(d.slow);"
"  document.getElementById('cad').textContent=(d.cad>0&&d.pat==='RHYTHMIC')?d.cad.toFixed(1)+' Hz':(d.pat==='ACTIVE'?'BURST':'--');"
"  document.getElementById('meta').textContent=`${d.pkt} pkt/s \\u2022 ${d.rssi} dBm \\u2022 ${d.diff.length} subcarriers`;"
"  if(d.diff&&d.diff.length){cols.push(d.diff);if(cols.length>MAX_COLS)cols.shift();}"
"  histTot.push(d.mot);histFast.push(d.fast);histSlow.push(d.slow);"
"  if(histTot.length>MAX_COLS){histTot.shift();histFast.shift();histSlow.shift();}"
"  if(d.pat!==lastPat&&d.pat!=='STILL'){"
"   addEvent(d.pat==='RHYTHMIC'?`RHYTHMIC ${d.cad.toFixed(1)} Hz`:`${d.pat} (${Math.round(d.mot)})`);"
"  }lastPat=d.pat;"
"  drawAll(d.diff);"
" }catch(e){}"
"}"
"setInterval(poll,95);poll();"
"</script></body></html>";

static esp_err_t http_index_handler(httpd_req_t *req)
{
    s_last_viewer_us = esp_timer_get_time();
    if (!s_sensing_active) {
        start_sensing();
    }
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, INDEX_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t http_csi_api_handler(httpd_req_t *req)
{
    s_last_viewer_us = esp_timer_get_time();
    if (!s_sensing_active) {
        start_sensing();
    }

    uint8_t diff_copy[CSI_MAX_SUB];
    uint8_t n_sub;
    float mot, fast, slow, pk, cad;
    int pkt_rate, rssi;
    uint32_t seq;
    motion_pattern_t pat;

    portENTER_CRITICAL(&s_state_mux);
    n_sub = (s_last_nsub > CSI_MAX_SUB) ? CSI_MAX_SUB : s_last_nsub;
    memcpy(diff_copy, s_diff_u8, n_sub);
    mot = s_motion_score;
    fast = s_fast_score;
    slow = s_slow_score;
    pk = s_peak_score;
    cad = s_cadence_hz;
    pkt_rate = s_pkt_rate;
    rssi = s_rssi;
    seq = s_seq_id;
    pat = s_pattern;
    portEXIT_CRITICAL(&s_state_mux);

    char *json = malloc(768);
    if (json == NULL) {
        return httpd_resp_send_500(req);
    }

    int pos = snprintf(json, 768,
                       "{\"seq\":%" PRIu32 ",\"pat\":\"%s\",\"mot\":%.1f,\"fast\":%.1f,"
                       "\"slow\":%.1f,\"pk\":%.1f,\"cad\":%.2f,\"pkt\":%d,\"rssi\":%d,\"diff\":[",
                       seq, pattern_to_str(pat), mot, fast, slow, pk, cad, pkt_rate, rssi);
    for (uint8_t i = 0; i < n_sub && pos < 750; i++) {
        pos += snprintf(json + pos, 768 - pos, "%s%u", i ? "," : "", diff_copy[i]);
    }
    snprintf(json + pos, 768 - pos, "]}");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t res = httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    free(json);
    return res;
}

static void start_webserver(void)
{
    if (s_httpd != NULL) {
        return;
    }
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 4;
    cfg.stack_size = 4096;
    cfg.lru_purge_enable = true;

    if (httpd_start(&s_httpd, &cfg) != ESP_OK) {
        s_httpd = NULL;
        return;
    }

    const httpd_uri_t index_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = http_index_handler,
    };
    const httpd_uri_t api_uri = {
        .uri = "/api/csi",
        .method = HTTP_GET,
        .handler = http_csi_api_handler,
    };
    httpd_register_uri_handler(s_httpd, &index_uri);
    httpd_register_uri_handler(s_httpd, &api_uri);
}

static void stop_webserver(void)
{
    if (s_httpd != NULL) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
    }
}

void csi_radar_on_got_ip(void)
{
    if (s_csi_queue == NULL) {
        s_csi_queue = xQueueCreate(16, sizeof(csi_frame_t));
    }
    if (s_radar_task == NULL) {
        xTaskCreate(radar_task, "csi_radar", 5120, NULL, 3, &s_radar_task);
    }
    start_webserver();
}

void csi_radar_on_disconnected(void)
{
    s_cli_watching = false;
    stop_sensing();
    stop_webserver();
}

/* --- CLI 'motion' / 'radar' command --- */

static struct {
    struct arg_int *seconds;
    struct arg_end *end;
} s_motion_args;

static int cmd_motion(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&s_motion_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, s_motion_args.end, argv[0]);
        return 1;
    }

    if (!wifi_cli_get_link_info(s_ap_bssid, &s_gw_ip_be, &s_sta_ip_be)) {
        printf("Wi-Fi is not connected. Use 'connect <ssid> <password>' first.\n");
        return 1;
    }

    int max_sec = 0;
    if (s_motion_args.seconds->count > 0) {
        max_sec = s_motion_args.seconds->ival[0];
        if (max_sec < 1) {
            max_sec = 1;
        }
    }

    ip4_addr_t ip4 = { .addr = s_sta_ip_be };
    printf("Wi-Fi CSI Motion Radar active!\n");
    printf("Open Motion Map in browser: http://" IPSTR "/\n", IP2STR(&ip4));
    printf("Press Enter or 'q' to stop.\n\n");

    s_cli_watching = true;
    s_last_viewer_us = esp_timer_get_time();
    start_sensing();

    int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);
    }

    int64_t start_us = esp_timer_get_time();

    while (wifi_cli_is_connected()) {
        if (max_sec > 0 && (esp_timer_get_time() - start_us) >= (int64_t)max_sec * 1000000LL) {
            break;
        }

        char ch = 0;
        if (read(STDIN_FILENO, &ch, 1) == 1) {
            if (ch == 'q' || ch == 'Q' || ch == '\r' || ch == '\n' || ch == 0x03) {
                break;
            }
        }

        float mot, fast, slow, cad;
        int pkt_rate, rssi;
        motion_pattern_t pat;
        portENTER_CRITICAL(&s_state_mux);
        mot = s_motion_score;
        fast = s_fast_score;
        slow = s_slow_score;
        cad = s_cadence_hz;
        pkt_rate = s_pkt_rate;
        rssi = s_rssi;
        pat = s_pattern;
        portEXIT_CRITICAL(&s_state_mux);

        int bars = (int)lroundf((mot / 100.0f) * 24.0f);
        if (bars < 0) bars = 0;
        if (bars > 24) bars = 24;

        char meter[25];
        for (int i = 0; i < 24; i++) {
            meter[i] = (i < bars) ? '#' : '.';
        }
        meter[24] = '\0';

        printf("\r[%s] %-8s M:%3.0f F:%3.0f S:%3.0f ", meter, pattern_to_str(pat), mot, fast, slow);
        if (pat == MOTION_RHYTHMIC && cad > 0.0f) {
            printf("(%3.1fHz) ", cad);
        } else {
            printf("        ");
        }
        printf("| %2d pkt/s | %d dBm  ", pkt_rate, rssi);
        fflush(stdout);

        vTaskDelay(pdMS_TO_TICKS(100));
    }

    if (flags >= 0) {
        fcntl(STDIN_FILENO, F_SETFL, flags);
    }
    s_cli_watching = false;
    s_last_viewer_us = esp_timer_get_time();
    printf("\nStopped radar.\n");
    return 0;
}

void csi_radar_register_commands(void)
{
    s_motion_args.seconds = arg_int0("t", "time", "<sec>", "Optional run duration in seconds");
    s_motion_args.end = arg_end(1);

    const esp_console_cmd_t motion_cmd = {
        .command = "motion",
        .help = "Live Wi-Fi CSI motion radar & waterfall map (CLI + Web UI)",
        .hint = NULL,
        .func = &cmd_motion,
        .argtable = &s_motion_args,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&motion_cmd));

    const esp_console_cmd_t radar_cmd = {
        .command = "radar",
        .help = "Alias for 'motion'",
        .hint = NULL,
        .func = &cmd_motion,
        .argtable = &s_motion_args,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&radar_cmd));
}
