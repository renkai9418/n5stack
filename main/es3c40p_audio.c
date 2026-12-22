#include "es3c40p.h"
#include "note_buffer.h"
#include "note_boundary.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#if !CONFIG_MAGEAI_YIXING_Y2
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#endif
#include "esp_heap_caps.h"
#include "esp_opus_enc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

#define MIC_CHUNK_SAMPLES (BOARD_AUDIO_RATE / 50)
#define MIC_CHUNK_BYTES (MIC_CHUNK_SAMPLES * sizeof(int16_t))
#define NOTE_MAX_SAMPLES (BOARD_AUDIO_RATE * 60U * 60U)

#if CONFIG_MAGEAI_YIXING_Y2
static i2s_chan_handle_t mic;
#else
static esp_codec_dev_handle_t mic;
#endif
static atomic_bool recording;
static atomic_bool released;
static board_record_fn report;
static bool test_mode;
static board_voice_stream_t *voice_stream;
static board_voice_segment_fn submit_segment;

board_voice_stream_t *board_voice_stream_create(void)
{
    board_voice_stream_t *stream = heap_caps_calloc(1, sizeof(*stream), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (stream) {
        atomic_init(&stream->owners, 1);
        atomic_init(&stream->published, 0);
        atomic_init(&stream->finished, false);
        atomic_init(&stream->cancelled, false);
    }
    return stream;
}

void board_voice_stream_retain(board_voice_stream_t *stream)
{
    atomic_fetch_add(&stream->owners, 1);
}

void board_voice_stream_release(board_voice_stream_t *stream)
{
    if (stream && atomic_fetch_sub(&stream->owners, 1) == 1) free(stream);
}

board_voice_stream_t *board_note_stream_create(void)
{
    // Both display boards share PSRAM with LVGL, TLS, codec and text drafts.
    if (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < NOTE_RESERVE_BYTES + sizeof(board_voice_stream_t))
        return NULL;
    return board_voice_stream_create();
}

esp_err_t board_mic_init(i2c_master_bus_handle_t i2c)
{
#if CONFIG_MAGEAI_YIXING_Y2
    (void)i2c;
    const i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    esp_err_t err = i2s_new_channel(&channel, NULL, &mic);
    if (err != ESP_OK) return err;

    const i2s_std_config_t config = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(BOARD_AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {.mclk = I2S_GPIO_UNUSED, .bclk = GPIO_NUM_5, .ws = GPIO_NUM_3,
            .dout = I2S_GPIO_UNUSED, .din = GPIO_NUM_4},
    };
    err = i2s_channel_init_std_mode(mic, &config);
    // A single microphone releases the data line during the other slot.
    if (err == ESP_OK) err = gpio_set_pull_mode(GPIO_NUM_4, GPIO_PULLDOWN_ONLY);
    if (err != ESP_OK) {
        i2s_del_channel(mic);
        mic = NULL;
    }
    return err;
#else
    gpio_config_t amplifier = {.pin_bit_mask = 1ULL << 1, .mode = GPIO_MODE_OUTPUT};
    if (gpio_config(&amplifier) != ESP_OK || gpio_set_level(1, 1) != ESP_OK) {
        return ESP_FAIL;
    }
    if (i2c_master_probe(i2c, ES8311_CODEC_DEFAULT_ADDR >> 1, 50) != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }

    i2s_chan_handle_t rx;
    const i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    esp_err_t err = i2s_new_channel(&channel, NULL, &rx);
    if (err != ESP_OK) {
        return err;
    }
    const i2s_std_config_t i2s_config = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(BOARD_AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        // GPIO6 is ES8311 ASDOUT (I2S_DO on the board schematic).
        .gpio_cfg = {.mclk = 4, .bclk = 5, .ws = 7, .dout = I2S_GPIO_UNUSED, .din = 6},
    };
    err = i2s_channel_init_std_mode(rx, &i2s_config);
    if (err != ESP_OK) {
        return err;
    }
    err = i2s_channel_enable(rx);
    if (err != ESP_OK) {
        return err;
    }

    audio_codec_i2c_cfg_t control_cfg = {.bus_handle = i2c, .addr = ES8311_CODEC_DEFAULT_ADDR};
    audio_codec_i2s_cfg_t data_cfg = {.rx_handle = rx};
    const audio_codec_ctrl_if_t *control = audio_codec_new_i2c_ctrl(&control_cfg);
    const audio_codec_data_if_t *data = audio_codec_new_i2s_data(&data_cfg);
    const audio_codec_gpio_if_t *gpio = audio_codec_new_gpio();
    if (!control || !data || !gpio) {
        return ESP_ERR_NO_MEM;
    }
    es8311_codec_cfg_t codec_cfg = {
        .ctrl_if = control, .gpio_if = gpio, .codec_mode = ESP_CODEC_DEV_WORK_MODE_ADC,
        .pa_pin = -1, .use_mclk = true, .digital_mic = false, .no_dac_ref = true,
    };
    const audio_codec_if_t *codec = es8311_codec_new(&codec_cfg);
    if (!codec) {
        return ESP_FAIL;
    }
    esp_codec_dev_cfg_t device_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN, .codec_if = codec, .data_if = data,
    };
    mic = esp_codec_dev_new(&device_cfg);
    return mic ? ESP_OK : ESP_FAIL;
#endif
}

static esp_err_t open_microphone(void)
{
#if CONFIG_MAGEAI_YIXING_Y2
    return i2s_channel_enable(mic);
#else
    esp_codec_dev_sample_info_t format = {
        .sample_rate = BOARD_AUDIO_RATE, .channel = 1, .bits_per_sample = 16,
    };
    if (esp_codec_dev_open(mic, &format) != ESP_CODEC_DEV_OK) return ESP_FAIL;
    esp_codec_dev_set_in_gain(mic, 27);
    return ESP_OK;
#endif
}

static esp_err_t read_microphone(int16_t *pcm, size_t bytes)
{
#if CONFIG_MAGEAI_YIXING_Y2
    int32_t words[MIC_CHUNK_SAMPLES * 2];
    size_t received = 0;
    const size_t samples = bytes / sizeof(*pcm);
    const size_t expected = samples * 2 * sizeof(*words);
    const esp_err_t err = i2s_channel_read(mic, words, expected, &received, 1000);
    if (err != ESP_OK) return err;
    if (received != expected) return ESP_ERR_INVALID_SIZE;

    // Keep the Y2 microphone's right slot in the 16-bit mono stream.
    for (size_t i = 0; i < samples; i++) {
        pcm[i] = (int16_t)(words[i * 2 + 1] >> 16);
    }
    return ESP_OK;
#else
    return esp_codec_dev_read(mic, pcm, bytes) == ESP_CODEC_DEV_OK ? ESP_OK : ESP_FAIL;
#endif
}

static void close_microphone(void)
{
#if CONFIG_MAGEAI_YIXING_Y2
    i2s_channel_disable(mic);
#else
    esp_codec_dev_close(mic);
#endif
}

static esp_err_t record_opus(board_voice_stream_t *stream, size_t limit, bool note, bool continuation)
{
    esp_opus_enc_config_t config = {
        .sample_rate = BOARD_AUDIO_RATE, .channel = 1, .bits_per_sample = 16,
        .bitrate = 24000, .frame_duration = ESP_OPUS_ENC_FRAME_DURATION_60_MS,
        .application_mode = ESP_OPUS_ENC_APPLICATION_VOIP, .complexity = 3,
    };
    void *encoder = NULL;
    if (esp_opus_enc_open(&config, sizeof(config), &encoder) != ESP_AUDIO_ERR_OK) return ESP_FAIL;
    esp_err_t result = ESP_OK;
    {
        int16_t pcm[BOARD_AUDIO_RATE * BOARD_OPUS_FRAME_MS / 1000];
        size_t used = 0;
        unsigned packet = 0;
        note_boundary_t boundary = {.continuation = continuation};
        while (!atomic_load(&stream->cancelled)) {
            size_t frame_bytes = 0;
            while (frame_bytes < sizeof(pcm) && used < limit &&
                   !atomic_load(&released) && !atomic_load(&stream->cancelled)) {
                const size_t remaining = limit - used;
                const size_t bytes = remaining < MIC_CHUNK_BYTES ? remaining : MIC_CHUNK_BYTES;
                result = read_microphone(pcm + frame_bytes / sizeof(*pcm), bytes);
                if (result != ESP_OK) break;
                frame_bytes += bytes;
                used += bytes;
            }
            if (result != ESP_OK || atomic_load(&stream->cancelled)) break;
            if (!frame_bytes && (!note || packet * BOARD_OPUS_FRAME_SAMPLES >=
                board_note_encoded_samples(used / sizeof(int16_t)))) break;
            if (packet >= BOARD_OPUS_MAX_PACKETS) {
                result = ESP_ERR_INVALID_SIZE;
                break;
            }
            memset((uint8_t *)pcm + frame_bytes, 0, sizeof(pcm) - frame_bytes);
            esp_audio_enc_in_frame_t input = {.buffer = (uint8_t *)pcm, .len = sizeof(pcm)};
            esp_audio_enc_out_frame_t output = {
                .buffer = stream->packets[packet].data, .len = BOARD_OPUS_MAX_PACKET,
            };
            if (esp_opus_enc_process(encoder, &input, &output) != ESP_AUDIO_ERR_OK ||
                !output.encoded_bytes || output.encoded_bytes > BOARD_OPUS_MAX_PACKET) {
                result = ESP_FAIL;
                break;
            }
            stream->packets[packet].bytes = output.encoded_bytes;
            atomic_store(&stream->published, ++packet);
            if (note && frame_bytes && note_end_frame(&boundary, packet, pcm, frame_bytes / sizeof(*pcm))) {
                limit = used; // Flush the encoder tail without reading another microphone frame.
            }
        }
        stream->samples = used / sizeof(int16_t);
        stream->steady_noise = note && note_steady_noise(&boundary, stream->samples);
        stream->encoded_samples = note ? board_note_encoded_samples(stream->samples) : stream->samples;
    }
    esp_opus_enc_close(encoder);
    return result;
}

static esp_err_t record_streams(board_voice_stream_t *stream, board_voice_segment_fn submit)
{
    esp_err_t result = open_microphone();
    if (result != ESP_OK) {
        atomic_store(&stream->finished, true);
        board_voice_stream_release(stream);
        return result;
    }
    unsigned total = 0;
    for (;;) {
        // The Studio worker retains this segment and can upload each published
        // packet while the microphone is still collecting the rest of it.
        if (submit && !submit(stream)) result = ESP_ERR_TIMEOUT;
        else {
            const unsigned remaining = NOTE_MAX_SAMPLES - total;
            const unsigned cap = NOTE_MAX_FRAMES * BOARD_OPUS_FRAME_SAMPLES;
            const size_t bytes = (remaining < cap ? remaining : cap) * sizeof(int16_t);
            result = record_opus(stream, submit ? bytes : BOARD_AUDIO_MAX_BYTES, submit != NULL, total != 0);
        }
        const bool cancelled = atomic_load(&stream->cancelled);
        stream->complete = result == ESP_OK && !cancelled;
        total += stream->samples;
        atomic_store(&stream->finished, true);
        board_voice_stream_release(stream);
        if (!submit || result != ESP_OK || cancelled || atomic_load(&released) || total >= NOTE_MAX_SAMPLES) break;
        stream = board_note_stream_create();
        if (!stream) {
            result = ESP_ERR_NO_MEM;
            break;
        }
    }
    close_microphone();
    return result;
}

static void record_task(void *arg)
{
    (void)arg;
    bool diagnostic = test_mode;
    board_record_fn callback = report;
    board_voice_stream_t *stream = voice_stream;
    if (stream) {
        const esp_err_t result = record_streams(stream, submit_segment);
        atomic_store(&recording, false);
        callback(NULL, 0, result, false, true);
        vTaskDeleteWithCaps(NULL);
        return;
    }
    size_t limit = diagnostic ? BOARD_AUDIO_RATE * 2 : BOARD_AUDIO_MAX_BYTES;
    int16_t *samples = heap_caps_malloc(limit, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    size_t used = 0;
    esp_err_t result = ESP_ERR_NO_MEM;
    if (samples) {
        result = open_microphone();
        if (result == ESP_OK) {
            while (used < limit && (diagnostic || !atomic_load(&released))) {
                size_t bytes = limit - used < MIC_CHUNK_BYTES ? limit - used : MIC_CHUNK_BYTES;
                result = read_microphone(samples + used / sizeof(*samples), bytes);
                if (result != ESP_OK) break;
                used += bytes;
            }
            close_microphone();
        }
    }
    callback(samples, used, result, diagnostic, false);
    atomic_store(&recording, false);
    vTaskDelete(NULL);
}

static esp_err_t start_capture(bool diagnostic, board_voice_stream_t *stream, board_voice_segment_fn segment,
    board_record_fn finished)
{
    if (!mic) {
        return ESP_ERR_INVALID_STATE;
    }
    if (atomic_exchange(&recording, true)) {
        return ESP_ERR_INVALID_STATE;
    }
    test_mode = diagnostic;
    report = finished;
    voice_stream = stream;
    submit_segment = segment;
    if (stream) board_voice_stream_retain(stream);
    atomic_store(&released, false);
    BaseType_t created = stream ?
        xTaskCreateWithCaps(record_task, "es3c40p-opus", 65536, NULL, 5, NULL,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) :
        xTaskCreate(record_task, "es3c40p-record", 6144, NULL, 5, NULL);
    if (created != pdPASS) {
        board_voice_stream_release(stream);
        atomic_store(&recording, false);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t board_mic_begin(bool diagnostic, board_voice_stream_t *stream, board_record_fn finished)
{
    return start_capture(diagnostic, stream, NULL, finished);
}

esp_err_t board_mic_begin_note(board_voice_stream_t *stream, board_voice_segment_fn segment, board_record_fn finished)
{
    return start_capture(false, stream, segment, finished);
}

void board_mic_end(void)
{
    atomic_store(&released, true);
}
