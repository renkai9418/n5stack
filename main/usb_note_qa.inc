// Included only in explicit Y2 QA builds. The host arms one new note and
// pulls immutable packets from the active FIFO head, never from an old draft.
static void local_note_command(const char *line)
{
    if (!strcmp(line, "qa-note-off")) {
        local_note_until = 0;
        status("qa-note-off", NULL);
        return;
    }
    if (!usb_serial_jtag_is_connected()) return;
    if (!strcmp(line, "qa-note-arm") && !note_active && !capture_active) {
        local_note_until = esp_timer_get_time() + 600000000LL;
        status("qa-note-ready", NULL);
        return;
    }
    board_voice_stream_t *head = note_head(&note_buffer);
    if (!note_active || !local_note || !head || !atomic_load(&head->finished) ||
        !head->complete || !head->samples || note_upload.aborting || note_upload.progress.paused) return;

    unsigned job, start;
    const unsigned count = atomic_load(&head->published);
    if (sscanf(line, "qa-note-get %u %u", &job, &start) == 2) {
        if (!job && !start && !note_upload.in_flight) {
            if (++next_note_job == 0) ++next_note_job;
            note_upload.in_flight = next_note_job;
        }
        if ((job && job != note_upload.in_flight) || (!job && start) || start >= count) return;
        for (unsigned i = start; i < count && i < start + 6; ++i) {
            const board_opus_packet_t *packet = &head->packets[i];
            size_t n;
            if (mbedtls_base64_encode(audio_base64, sizeof(audio_base64), &n, packet->data, packet->bytes)) return;
            audio_base64[n] = 0;
            cJSON *frame = cJSON_CreateObject();
            if (!frame) return;
            cJSON_AddStringToObject(frame, "type", "qa-note-opus");
            cJSON_AddNumberToObject(frame, "job", note_upload.in_flight);
            cJSON_AddNumberToObject(frame, "index", i);
            cJSON_AddNumberToObject(frame, "frames", count);
            cJSON_AddNumberToObject(frame, "samples", head->encoded_samples);
            cJSON_AddStringToObject(frame, "data", (const char *)audio_base64);
            write_frame(frame);
        }
        return;
    }
    if (!note_upload.in_flight || strncmp(line, "qa-note-reply ", 14)) return;
    cJSON *reply = cJSON_Parse(line + 14);
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(reply, "job");
    const cJSON *samples = cJSON_GetObjectItemCaseSensitive(reply, "audioSamples");
    const cJSON *text = cJSON_GetObjectItemCaseSensitive(reply, "transcript");
    if (cJSON_IsNumber(id) && id->valuedouble == note_upload.in_flight &&
        cJSON_IsNumber(samples) && samples->valuedouble == head->encoded_samples && cJSON_IsString(text)) {
        studio_result_t result = {
            .kind = STUDIO_NOTE, .note_job = note_upload.in_flight, .data = reply,
            .samples = head->samples, .encoded_samples = head->encoded_samples,
            .attempts = 1, .http_status = 200, .frames = count,
        };
        speech_metrics(&result, "qa-note-metrics");
        note_result(&result);
    }
    cJSON_Delete(reply);
}
