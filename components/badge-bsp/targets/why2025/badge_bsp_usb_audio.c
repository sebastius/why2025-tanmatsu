// SPDX-FileCopyrightText: 2026 why2025-tanmatsu contributors
// SPDX-License-Identifier: MIT
//
// Headphones on the WHY2025 badge: a USB audio (UAC 1.0) device on the bottom USB-C port, when the audio output
// setting says so (bsp_audio_set_output(), in NVS). The port gives no 5 V of its own; its VBUS has 5 V while the
// side port is on USB power, or comes from a powered hub.
//
// badge_bsp_audio.c hands what apps write to their I2S channel to why2025_usb_audio_write() while a device is
// connected: in stereo, at the app's volume, converted to the device's sample rate (linear interpolation).
// The device sets the pace: the write blocks while its buffer is full, as the I2S write does.
//
// Apps with USB input (mouse, keyboard, gamepad) install the USB host themselves. When the BSP has installed it
// first, their install, event handling and uninstall calls are answered here (-Wl,--wrap, see CMakeLists.txt)
// and they share the BSP's host: their devices and the audio device work side by side. When an app installed it
// first, the BSP only adds its UAC client to it.

#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "soc/usb_dwc_struct.h"
#include "usb/uac_host.h"
#include "usb/usb_helpers.h"
#include "usb/usb_host.h"
#include "why2025_usb_audio.h"

static char const TAG[] = "BSP USB audio";

#define BUFFER_BYTES    (16 * 1024)  // about 85 ms at 48 kHz stereo
#define WRITE_FRAMES    256          // per write into the device's buffer: a timeout drops at most this much
#define USB_PRIORITY    20           // above the apps' audio tasks: a late refill is a gap in the sound
#define MAX_OUT_FRAMES  1600         // 256 input frames at up to 6x (8 kHz -> 48 kHz)

esp_err_t bsp_power_set_usb_host_boost_enabled(bool enable);

esp_err_t __real_usb_host_install(const usb_host_config_t* config);
esp_err_t __real_usb_host_uninstall(void);
esp_err_t __real_usb_host_lib_handle_events(TickType_t timeout_ticks, uint32_t* event_flags_ret);
esp_err_t __real_usb_host_device_free_all(void);
esp_err_t __real_usb_host_client_register(const usb_host_client_config_t* client_config,
                                          usb_host_client_handle_t*        client_hdl_ret);

typedef struct {
    bool                     is_driver;
    uint8_t                  addr, iface;
    int                      event;
    uac_host_device_handle_t handle;
} usb_audio_event_t;

static void set_fsls_only(void);
static bool                     started;
static bool                     host_owner;  // the BSP installed the USB host
static TaskHandle_t             lib_task;
static QueueHandle_t            events;
static SemaphoreHandle_t        dev_lock;
static uac_host_device_handle_t device;     // open and streaming
static uint32_t                 dev_rate;
static uint8_t                  dev_channels;
static int16_t*                 out_buf;    // MAX_OUT_FRAMES stereo (or mono) frames
static volatile bool            bsp_registering;  // the BSP's own USB clients are registering, not the app's
static TaskHandle_t             replug_task;
static volatile int64_t         replug_until;     // until then, sound waits for the device rather than the speaker
static volatile uint8_t         dev_volume = 40;  // the master volume: set on the device itself

// Resampler state: the previous input frame and the position between it and the next one (Q16)
static uint32_t res_src_rate;
static uint32_t res_step;
static uint32_t res_phase;
static int32_t  res_prev_l, res_prev_r;

// Diagnostics, logged every 10 s while playing: the device's buffer ran low, writes that timed out
static volatile uint32_t stat_low, stat_dropped;
static int64_t           stat_next_log;

// ---- The USB host, shared with apps ----

static void lib_task_entry(void* arg) {
    (void)arg;
    for (;;) {
        uint32_t flags = 0;
        __real_usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            __real_usb_host_device_free_all();  // the host stays installed for the app's lifetime
        }
    }
}

static bool shared_with_app(void) {
    return host_owner && xTaskGetCurrentTaskHandle() != lib_task;
}

esp_err_t __wrap_usb_host_install(const usb_host_config_t* config) {
    if (host_owner) {
        ESP_LOGI(TAG, "the app shares the BSP's USB host");
        return ESP_OK;
    }
    return __real_usb_host_install(config);
}

esp_err_t __wrap_usb_host_uninstall(void) {
    if (host_owner) return ESP_OK;
    return __real_usb_host_uninstall();
}

esp_err_t __wrap_usb_host_lib_handle_events(TickType_t timeout_ticks, uint32_t* event_flags_ret) {
    if (shared_with_app()) {
        // The BSP's task handles the library events; the app's loop just waits.
        if (event_flags_ret) *event_flags_ret = 0;
        vTaskDelay(timeout_ticks == portMAX_DELAY ? pdMS_TO_TICKS(1000) : (timeout_ticks ? timeout_ticks : 1));
        return ESP_ERR_TIMEOUT;
    }
    return __real_usb_host_lib_handle_events(timeout_ticks, event_flags_ret);
}

esp_err_t __wrap_usb_host_device_free_all(void) {
    if (shared_with_app()) return ESP_OK;
    return __real_usb_host_device_free_all();
}

// An app's USB client (a mouse or keyboard driver) learns only of devices connected after it registered, but
// with the BSP's host the devices on the port were found at boot. So once the app's clients are in, the port is
// powered off and on, when it holds anything besides the audio device and hubs: all of it is connected anew.
esp_err_t __wrap_usb_host_client_register(const usb_host_client_config_t* client_config,
                                          usb_host_client_handle_t*        client_hdl_ret) {
    esp_err_t res = __real_usb_host_client_register(client_config, client_hdl_ret);
    if (res == ESP_OK && host_owner && !bsp_registering && replug_task) xTaskNotifyGive(replug_task);
    return res;
}

static void probe_client_cb(const usb_host_client_event_msg_t* event, void* arg) {
    (void)event;
    (void)arg;
}

// An ASCII copy of a USB string descriptor (UTF-16).
static void usb_string(const usb_str_desc_t* d, char* out, size_t size) {
    size_t n = 0;
    if (d) {
        for (size_t i = 0; i < (d->bLength - 2) / 2 && n + 1 < size; i++) {
            uint16_t c = d->wData[i];
            out[n++]   = c >= 0x20 && c < 0x7f ? (char)c : '?';
        }
    }
    out[n] = 0;
}

static void log_device(usb_device_handle_t h, const usb_device_desc_t* dd) {
    usb_device_info_t info;
    if (!dd || usb_host_device_info(h, &info) != ESP_OK) return;
    char maker[48], product[48];
    usb_string(info.str_desc_manufacturer, maker, sizeof(maker));
    usb_string(info.str_desc_product, product, sizeof(product));
    ESP_LOGI(TAG, "USB device %u: %04x:%04x, class %02x, \"%s\" \"%s\"", info.dev_addr, dd->idVendor, dd->idProduct,
             dd->bDeviceClass, maker, product);
}

static bool has_other_devices(void) {
    usb_host_client_handle_t        client = NULL;
    const usb_host_client_config_t  config = {.is_synchronous    = false,
                                              .max_num_event_msg = 4,
                                              .async             = {.client_event_callback = probe_client_cb}};
    bsp_registering = true;
    esp_err_t res   = usb_host_client_register(&config, &client);
    bsp_registering = false;
    if (res != ESP_OK) return false;
    uint8_t addrs[16];
    int     count = 0;
    usb_host_device_addr_list_fill(sizeof(addrs), addrs, &count);
    bool other = false;
    for (int i = 0; i < count && !other; i++) {
        usb_device_handle_t h;
        if (usb_host_device_open(client, addrs[i], &h) != ESP_OK) continue;
        const usb_device_desc_t*  dd  = NULL;
        const usb_config_desc_t*  cfg = NULL;
        usb_host_get_device_descriptor(h, &dd);
        usb_host_get_active_config_descriptor(h, &cfg);
        log_device(h, dd);
        if (dd && dd->bDeviceClass != USB_CLASS_HUB && cfg) {
            int offset = 0;
            const usb_standard_desc_t* d = (const usb_standard_desc_t*)cfg;
            while ((d = usb_parse_next_descriptor_of_type(d, cfg->wTotalLength, USB_B_DESCRIPTOR_TYPE_INTERFACE,
                                                          &offset)) != NULL) {
                const usb_intf_desc_t* intf = (const usb_intf_desc_t*)d;
                if (intf->bInterfaceClass != USB_CLASS_AUDIO && intf->bInterfaceClass != USB_CLASS_HUB) other = true;
            }
        }
        usb_host_device_close(client, h);
    }
    usb_host_client_deregister(client);
    return other;
}

int     why2025_usb_new_devices(void);      // badge_bsp_usb_keyboard.c
int64_t why2025_usb_last_new_device(void);  // badge_bsp_usb_keyboard.c

static void replug_task_entry(void* arg) {
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        // Wait until the app's drivers are all in: another registration restarts the wait.
        while (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(300))) {
        }
        if (!has_other_devices()) continue;
        ESP_LOGI(TAG, "reconnecting the USB devices so the app sees them");
        int before = why2025_usb_new_devices();  // all since the start, so what was connected
        for (int attempt = 0; attempt < 2; attempt++) {
            int count    = why2025_usb_new_devices();
            replug_until = esp_timer_get_time() + 3 * 1000 * 1000;
            usb_host_lib_set_root_port_power(false);
            vTaskDelay(pdMS_TO_TICKS(200));
            set_fsls_only();
            usb_host_lib_set_root_port_power(true);
            // A device that fails to enumerate stays away until the port is powered again.
            for (int i = 0; i < 40 && why2025_usb_new_devices() - count < before; i++) vTaskDelay(pdMS_TO_TICKS(100));
            count = why2025_usb_new_devices() - count;
            if (count >= before) break;
            ESP_LOGW(TAG, "%d of %d USB devices came back", count, before);
        }
    }
}

// Full/low speed only (see why2025_usb_audio_start). A write while the core is still in its soft reset is lost:
// wait for the reset to finish, then check that it held.
static void set_fsls_only(void) {
    for (int i = 0; i < 1000 && USB_DWC_HS.grstctl_reg.csftrst; i++) esp_rom_delay_us(1);
    for (int i = 0; i < 100 && !USB_DWC_HS.hcfg_reg.fslssupp; i++) {
        USB_DWC_HS.hcfg_reg.fslssupp = 1;
        if (!USB_DWC_HS.hcfg_reg.fslssupp) esp_rom_delay_us(10);
    }
}

// The USB stack soft-resets the controller whenever the root port recovers (after every disconnect, also the
// power cycle above), and that clears the FS/LS-only bit: set it again before the port is powered.
void __real_usb_dwc_hal_core_soft_reset(void* hal);
void __wrap_usb_dwc_hal_core_soft_reset(void* hal) {
    __real_usb_dwc_hal_core_soft_reset(hal);
    if (host_owner) set_fsls_only();
}

bool why2025_usb_audio_owns_port(void) {
    return host_owner;  // the BSP's USB host (keyboard, headphones) keeps the port
}

// ---- The UAC device ----

static void driver_cb(uint8_t addr, uint8_t iface, const uac_host_driver_event_t event, void* arg) {
    usb_audio_event_t e = {.is_driver = true, .addr = addr, .iface = iface, .event = event};
    xQueueSend(events, &e, 0);
}

static void device_cb(uac_host_device_handle_t handle, const uac_host_device_event_t event, void* arg) {
    if (event == UAC_HOST_DEVICE_EVENT_TX_DONE) {
        stat_low++;  // the buffer fell below its threshold (a quarter): the writer is not keeping up
        return;
    }
    if (event == UAC_HOST_DEVICE_EVENT_RX_DONE) return;
    usb_audio_event_t e = {.is_driver = false, .handle = handle, .event = event};
    xQueueSend(events, &e, 0);
}

// The best format: stereo, 16 bit, 48 kHz (else 44.1 kHz, else what the device has).
static bool pick_format(uac_host_device_handle_t h, uac_host_stream_config_t* out) {
    uac_host_dev_info_t info = {0};
    if (uac_host_get_device_info(h, &info) != ESP_OK) return false;
    int best_score = -1;
    for (int alt = 1; alt <= info.iface_alt_num; alt++) {
        uac_host_dev_alt_param_t p;
        if (uac_host_get_device_alt_param(h, alt, &p) != ESP_OK) continue;
        if (p.bit_resolution != 16 || p.subframe_size != 2 || p.channels < 1 || p.channels > 2) continue;
        uint32_t rate = 0;
        if (p.sample_freq_type == 0) {
            if (48000 >= p.sample_freq_lower && 48000 <= p.sample_freq_upper) rate = 48000;
            else if (44100 >= p.sample_freq_lower && 44100 <= p.sample_freq_upper) rate = 44100;
            else rate = p.sample_freq_upper;
        } else {
            for (int i = 0; i < p.sample_freq_type && i < UAC_FREQ_NUM_MAX; i++) {
                if (p.sample_freq[i] == 48000) rate = 48000;
                else if (p.sample_freq[i] == 44100 && rate != 48000) rate = 44100;
            }
            if (!rate) rate = p.sample_freq[0];
        }
        int score = (p.channels == 2 ? 100 : 0) + (rate == 48000 ? 5 : rate == 44100 ? 3 : 0);
        if (score > best_score) {
            best_score       = score;
            out->channels    = p.channels;
            out->bit_resolution = 16;
            out->sample_freq = rate;
            out->flags       = 0;
        }
    }
    return best_score >= 0;
}

static void open_device(uint8_t addr, uint8_t iface) {
    if (device) return;
    uac_host_device_config_t cfg = {.addr             = addr,
                                    .iface_num        = iface,
                                    .buffer_size      = BUFFER_BYTES,
                                    .buffer_threshold = BUFFER_BYTES / 4,
                                    .callback         = device_cb,
                                    .buffer_heap_caps = MALLOC_CAP_SPIRAM};
    uac_host_device_handle_t h   = NULL;
    if (uac_host_device_open(&cfg, &h) != ESP_OK) {
        ESP_LOGE(TAG, "cannot open the audio device");
        return;
    }
    uac_host_stream_config_t stream = {0};
    if (!pick_format(h, &stream) || uac_host_device_start(h, &stream) != ESP_OK) {
        ESP_LOGE(TAG, "no 16-bit PCM output on this device, or it did not start");
        uac_host_device_close(h);
        return;
    }
    uac_host_device_set_mute(h, dev_volume == 0);
    uac_host_device_set_volume(h, dev_volume);
    xSemaphoreTake(dev_lock, portMAX_DELAY);
    dev_rate     = stream.sample_freq;
    dev_channels = stream.channels;
    res_src_rate = 0;  // the resampler starts over
    device       = h;
    xSemaphoreGive(dev_lock);
    replug_until = 0;
    ESP_LOGI(TAG, "headphones: USB audio device, %lu Hz %s", (unsigned long)dev_rate,
             dev_channels == 2 ? "stereo" : "mono");
}

static void close_device(uac_host_device_handle_t h) {
    xSemaphoreTake(dev_lock, portMAX_DELAY);
    bool ours = h == device;
    if (ours) device = NULL;
    xSemaphoreGive(dev_lock);
    uac_host_device_close(h);
    if (ours) ESP_LOGI(TAG, "USB audio device gone: back to the speaker");
}

static void event_task_entry(void* arg) {
    (void)arg;
    for (;;) {
        usb_audio_event_t e;
        if (xQueueReceive(events, &e, portMAX_DELAY) != pdTRUE) continue;
        if (e.is_driver) {
            if (e.event != UAC_HOST_DRIVER_EVENT_TX_CONNECTED) continue;
            // Starting the stream while another device on the hub is still enumerating stalls that enumeration, and
            // the device (a wireless mouse's receiver) is often lost: wait until no more devices come.
            // Counted from now at least: this device itself may not have been counted yet.
            int64_t start = esp_timer_get_time();
            for (int i = 0; i < 30; i++) {
                int64_t last = why2025_usb_last_new_device();
                if (esp_timer_get_time() - (last > start ? last : start) >= 700 * 1000) break;
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            open_device(e.addr, e.iface);
        } else if (e.event == UAC_HOST_DRIVER_EVENT_DISCONNECTED) {
            close_device(e.handle);
        }
    }
}

// The USB host on the bottom USB-C port, owned by the BSP for the app's lifetime: for the USB keyboard
// (badge_bsp_usb_keyboard.c) and the headphones. Apps with USB input share it (see the top of this file).
static bool host_started;

esp_err_t why2025_usb_host_start(void) {
    if (host_started) return ESP_OK;
    host_started = true;
    bsp_power_set_usb_host_boost_enabled(true);  // bottom USB-C port -> the P4's USB
    // Full speed only: audio devices, mice and keyboards are full or low speed, and behind a high-speed (USB 2.0)
    // hub they would need its transaction translator, which ESP-IDF's host does not support ("TT is not
    // supported"). With the root port at full speed the hub runs at full speed too and passes them through.
    // usb_host_config_t.fsls_only does this, but needs USB DWC HAL support that ESP-IDF 6.0.2 lacks: set the
    // controller's FS/LS-only bit ourselves, before the root port is powered and reset.
    const usb_host_config_t host = {
        .skip_phy_setup = false, .root_port_unpowered = true, .intr_flags = ESP_INTR_FLAG_LOWMED};
    esp_err_t res = __real_usb_host_install(&host);
    if (res == ESP_ERR_INVALID_STATE) return ESP_OK;  // the app installed it already: the BSP adds its clients
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "USB host: %s", esp_err_to_name(res));
        return res;
    }
    set_fsls_only();
    usb_host_lib_set_root_port_power(true);
    host_owner = true;
    xTaskCreate(lib_task_entry, "bsp-usblib", 3072, NULL, USB_PRIORITY, &lib_task);
    xTaskCreate(replug_task_entry, "bsp-usbreplug", 3072, NULL, 5, &replug_task);
    return ESP_OK;
}

// While the BSP registers its own USB clients, the app's replug (above) is not triggered.
void why2025_usb_bsp_registering(bool on) {
    bsp_registering = on;
}

esp_err_t why2025_usb_audio_start(void) {
    if (started) return ESP_OK;
    events   = xQueueCreate(8, sizeof(usb_audio_event_t));
    dev_lock = xSemaphoreCreateMutex();
    out_buf  = heap_caps_malloc(MAX_OUT_FRAMES * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!events || !dev_lock || !out_buf) return ESP_ERR_NO_MEM;

    esp_err_t res = why2025_usb_host_start();
    if (res != ESP_OK) return res;
    const uac_host_driver_config_t uac = {.create_background_task = true,
                                          .task_priority          = USB_PRIORITY,
                                          .stack_size             = 3072,
                                          .core_id                = tskNO_AFFINITY,
                                          .callback               = driver_cb};
    bsp_registering = true;
    res             = uac_host_install(&uac);
    bsp_registering = false;
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "UAC driver: %s", esp_err_to_name(res));
        return res;
    }
    xTaskCreate(event_task_entry, "bsp-uac", 3072, NULL, 5, NULL);
    started = true;
    ESP_LOGI(TAG, "waiting for a USB audio device on the bottom USB-C port");
    return ESP_OK;
}

// The master volume goes to the device's own volume control: louder than the speaker's software scaling, and
// the sound itself is never scaled up, so it cannot clip.
void why2025_usb_audio_set_volume(uint8_t percentage) {
    dev_volume = percentage;
    if (!device || !dev_lock) return;
    xSemaphoreTake(dev_lock, portMAX_DELAY);
    if (device) {
        uac_host_device_set_mute(device, percentage == 0);
        uac_host_device_set_volume(device, percentage);
    }
    xSemaphoreGive(dev_lock);
}

static bool replugging(void) {
    return replug_until && esp_timer_get_time() < replug_until;
}

bool why2025_usb_audio_connected(void) {
    return device != NULL || replugging();
}

// ---- Playing ----

static inline int16_t clip16(int32_t v) {
    return v > 32767 ? 32767 : (v < -32768 ? -32768 : (int16_t)v);
}

esp_err_t why2025_usb_audio_write(const int16_t* in, size_t frames, bool stereo, uint32_t src_rate, int32_t gain_q15,
                                  uint32_t timeout_ms) {
    if (!out_buf || src_rate == 0) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(dev_lock, portMAX_DELAY);
    if (!device) {
        xSemaphoreGive(dev_lock);
        if (!replugging()) return ESP_ERR_INVALID_STATE;
        vTaskDelay(pdMS_TO_TICKS(frames * 1000 / src_rate) + 1);  // the device comes back: silence, in time
        return ESP_OK;
    }
    if (src_rate != res_src_rate) {
        res_src_rate = src_rate;
        res_step     = (uint32_t)(((uint64_t)src_rate << 16) / dev_rate);
        res_phase    = 0;
        res_prev_l = res_prev_r = 0;
    }
    esp_err_t res = ESP_OK;
    size_t    i   = 0;
    while (i < frames && res == ESP_OK) {
        size_t n = 0;  // output frames
        for (; i < frames; i++) {
            int32_t l = (int32_t)in[stereo ? 2 * i : i] * gain_q15 >> 15;
            int32_t r = stereo ? (int32_t)in[2 * i + 1] * gain_q15 >> 15 : l;
            while (res_phase < 65536 && n < MAX_OUT_FRAMES) {
                int32_t ol = res_prev_l + (int32_t)(((int64_t)(l - res_prev_l) * res_phase) >> 16);
                int32_t orr = res_prev_r + (int32_t)(((int64_t)(r - res_prev_r) * res_phase) >> 16);
                if (dev_channels == 2) {
                    out_buf[2 * n]     = clip16(ol);
                    out_buf[2 * n + 1] = clip16(orr);
                } else {
                    out_buf[n] = clip16((ol + orr) / 2);
                }
                n++;
                res_phase += res_step;
            }
            if (res_phase < 65536) break;  // the output buffer is full: send it, then go on with this frame
            res_phase -= 65536;
            res_prev_l = l;
            res_prev_r = r;
        }
        // In small pieces: the device's buffer takes a write only when all of it fits.
        uint32_t wait = timeout_ms < 50 ? 50 : timeout_ms;
        for (size_t k = 0; k < n && res == ESP_OK; k += WRITE_FRAMES) {
            size_t m = n - k < WRITE_FRAMES ? n - k : WRITE_FRAMES;
            res      = uac_host_device_write(device, (uint8_t*)(out_buf + k * dev_channels),
                                             m * dev_channels * sizeof(int16_t), pdMS_TO_TICKS(wait));
            if (res == ESP_ERR_TIMEOUT) {  // the device is not taking sound: drop it, do not stall
                stat_dropped += m;
                res = ESP_OK;
            }
        }
    }
    xSemaphoreGive(dev_lock);
    int64_t now = esp_timer_get_time();
    if (now >= stat_next_log) {
        if (stat_next_log) {
            ESP_LOGI(TAG, "last 10 s: buffer low %lu times, %lu frames dropped, from %lu Hz", (unsigned long)stat_low,
                     (unsigned long)stat_dropped, (unsigned long)src_rate);
        }
        stat_low = stat_dropped = 0;
        stat_next_log           = now + 10 * 1000 * 1000;
    }
    return res;
}
