"""Compile the current firmware handlers against deterministic host transports."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parents[1]
MAIN = ROOT / "main"
TESTS = ROOT / "tests"


def section(source, start, end):
    i = source.index(start)
    return source[i:source.index(end, i + len(start))]


def function(source, signature):
    return section(source, signature, "\n}") + "\n}\n"


def build_lvgl(out):
    src = ROOT / "managed_components/lvgl__lvgl"
    units = sorted((src / "src").rglob("*.c"))
    if not units:
        raise SystemExit("请先准备 ESP-IDF 项目依赖 managed_components/lvgl__lvgl。")
    (out / "lv_conf.h").write_bytes((TESTS / "host/lv_conf.h").read_bytes())

    def compile_unit(item):
        index, unit = item
        obj = out / f"lv{index}.o"
        subprocess.run([os.getenv("CC", "cc"), "-std=gnu11", "-DLV_CONF_INCLUDE_SIMPLE",
                        "-I", out, "-I", src, "-c", unit, "-o", obj], check=True)
        return obj

    with ThreadPoolExecutor(max_workers=6) as pool:
        subprocess.run(["ar", "rcs", out / "liblvgl.a", *pool.map(compile_unit, enumerate(units))], check=True)
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cjson", type=Path, default=Path(os.getenv("IDF_PATH", "")) / "components/json/cJSON")
    parser.add_argument("--ui", action="store_true", help="Build host LVGL and run both screens in three languages")
    parser.add_argument("--lvgl", type=Path, help="Reuse host liblvgl.a and lv_conf.h from this directory")
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    wifi, audio, app, screen = ((MAIN / name).read_text() for name in
                              ("es3c40p_wifi.c", "es3c40p_audio.c", "mageai.c", "es3c40p_screen.c"))
    studio = (MAIN / "mageai_studio.h").read_text()
    with TemporaryDirectory() as tmp:
        out = Path(tmp)
        cc = [os.environ.get("CC", "cc"), "-std=gnu11", "-Wno-deprecated-declarations",
              "-I", MAIN, "-I", out, "-I", args.cjson]
        if not (args.cjson / "cJSON.c").is_file():
            raise SystemExit("请设置 IDF_PATH 或用 --cjson 指定 cJSON 源码目录。")
        if args.sanitize:
            cc += ["-fsanitize=address,undefined"]

        def test(name, handler, extra=(), runs=((),)):
            # Some Linux host C libraries lack the IDF/BSD strlcpy function.
            shim = '#define strlcpy(dst,src,n) snprintf((dst),(n),"%s",(src))\n'
            (out / (name + ".inc")).write_text(shim + handler)
            subprocess.run([*cc, TESTS / (name + "_test.c"), args.cjson / "cJSON.c",
                            *extra, "-o", out / name], check=True)
            for params in runs:
                subprocess.run([out / name, *params], check=True)

        test("page_sync", function(screen, "void board_screen_schedule_page_sync(")
             + function(screen, "const char *board_screen_take_page_sync(")
             + function(app, "static void retry_session(")
             + function(app, "static void poll_wifi("))
        imports = (MAIN / "mageai_app_import.c").read_text()
        test("import_network", section(imports, "#define APP_IMPORT_PORT", "extern const char import_page")
             + section(imports, "static httpd_handle_t server;", "static esp_err_t page(")
             + function(imports, "static esp_err_t upload(") + function(imports, "static void clear_usb(")
             + function(imports, "void board_app_import_poll(")
             + function(imports, "const char *board_app_import_serial("), [MAIN / "app_package.c"])
        test("restart_guard", function(screen, "bool board_screen_has_unsaved_text(void)")
             + function(app, "static void end_pairing(") + function(app, "static bool pairing_active(void)\n{")
             + section(app, "static bool wifi_setup_busy(", "#define SCREEN_CHUNK_BYTES")
             + 'static void command(const char *line) {\n    if (false) {\n'
             + section(app, '    } else if (!strcmp(line, "ota-check")', '\n#endif')
             + section(app, '    } else if (!strcmp(line, "wifi-device-scan"))', '    } else if (!strcmp(line, "wifi-device-submit"))')
             + section(app, '    } else if (strcmp(line, "wifi-setup")', '    } else if (strcmp(line, "screen-settings")')
             + "    }\n}\nstatic void configure(const char *name) {\n"
             + "    cJSON *frame = cJSON_CreateString(name);\n    const cJSON *type = frame;\n"
             + section(app, '    if (cJSON_IsString(type) && !strcmp(type->valuestring, "studio-config"))',
                       '    if (cJSON_IsString(type) && !strcmp(type->valuestring, "relay-clock"))')
             + section(app, '    if (cJSON_IsString(type) && strcmp(type->valuestring, "wifi-config")',
                       '    if (waiting_wifi) {')
             + "}\n")
        for sd in (0, 1):
            test("app_install", function(screen, "static const char *field(const cJSON *record, const char *name)\n{")
                 + function(screen, "static const cJSON *installed_package(")
                 + section(screen, "static bool studio_storage_ready;", "static void open_app_import(")
                 + section(screen, "void board_screen_app_import_link(", "static void render_app_import(")
                 + function(screen, "void board_screen_studio_result("),
                 [f"-DCONFIG_MAGEAI_ES3C40P={sd}", MAIN / "app_package.c", MAIN / "es3c40p_strings.c"],
                 [(str(lang),) for lang in range(3)])
        test("session", section((MAIN / "es3c40p_wifi.h").read_text(), "#define BOARD_ANSWER_MAX_BYTES",
                                "esp_err_t board_wifi_init(")
             + section(wifi, "#define DRAFT_LIMIT", "static bool configured;")
             + section(wifi, "static struct {\n    char session[33];", "static bool copy_field(")
             + section(wifi, "#define WORKSTATION_URL_CAPACITY", "static cJSON *call(")
             + "static cJSON *call(const char *, const void *, size_t, const char *, bool, wifi_result_t *);\n"
             + section(wifi, "static bool remember_session_context(", "static void network_task(")
             + function(app, "static send_outcome_t delivery_outcome("))
        test("usb_receipt", function(app, "static void clear_receipt(void)")
             + function(app, "static void send_unconfirmed(uint32_t seq, const char *request_id)\n{")
             + function(app, "static void resolve_delivery(send_outcome_t outcome)\n{")
             + function(app, "static void usb_receipt(")
             + function(app, "static void finish_usb_request(")
             + function(app, "static void poll_receipt("))
        test("choice", function(wifi, "bool board_wifi_cancel_choice(")
             + function(wifi, "static cJSON *submit_choice_job(")
             + function(app, "static void screen_stop(")
             + function(app, "static void screen_choice(")
             + function(app, "static void expire_request("))
        test("agent_voice", section(studio, "typedef enum", "esp_err_t board_studio_init")
             + "static studio_result_t slot;\n#define board_studio_take_result(r) (*(r) = slot, true)\n"
             + section(app, "static int64_t studio_record_released;", "static bool waiting_transcript;")
             + function(app, "static void speech_timing(") + function(app, "static void speech_metrics(")
             + function(app, "static void poll_studio(")
             + "static void reset_link(void) {\n"
             + section(app.split('} else if (strcmp(line, "link-reset") == 0) {')[1],
                       "#if CONFIG_MAGEAI_DISPLAY_BOARD", "    } else {\n        status(\"unknown-command\"")
             + "}\n"
             + "static void confirm(void) {\n"
             + section(app.split('} else if (strcmp(line, "confirm") == 0) {')[1],
                       "#if CONFIG_MAGEAI_DISPLAY_BOARD", "#if CONFIG_MAGEAI_DISPLAY_BOARD\n#if CONFIG_MAGEAI_OTA_UPDATES")
             + "}\n"
             + function(app, "static void screen_draft_action(")
             + function(app, "static void resume_deferred_confirm("))
        test("note_upload", section(studio, "typedef enum", "esp_err_t board_studio_init")
             + section(audio, "#define NOTE_SEGMENT_BYTES", "#if CONFIG_MAGEAI_YIXING_Y2")
             + section(audio, "board_voice_stream_t *board_voice_stream_create(", "esp_err_t board_mic_init(")
             + function(audio, "static esp_err_t record_streams(")
             + section(app, "static bool note_active;", "static int64_t studio_record_released;")
             + function(app, "static bool submit_note_segment(")
             + section(app, "static void abort_note(", "static void handle_recording(")
             + section(app, "static void handle_recording(", "    if (result.streamed)") + "}\n")
        if args.ui or args.lvgl:
            lvgl = args.lvgl or build_lvgl(out)
            handlers = (section(screen, "static unsigned draft_ticket =", "static void set_screen_awake(")
                        + section(screen, "static lv_obj_t *choice_panel;", "static lv_obj_t *wifi_setup_panel;")
                        + section(screen, "enum {\n    PAPER =", "typedef enum {\n    SHELL_HOME")
                        + section(screen, "static lv_obj_t *plain(", "static void draw_qr(")
                        + section(screen, "static lv_obj_t *column(", "static void show_composer(")
                        + section(screen, "static void set_stop_turn(", "static void on_action(")
                        + function(screen, "static lv_obj_t *control(")
                        + function(screen, "static lv_obj_t *shell_button(")
                        + function(screen, "static const char *field(const cJSON *record, const char *name)\n{")
                        + function(screen, "static lv_obj_t *detail(")
                        + function(screen, "static const cJSON *installed_package(")
                        + function(screen, "static const char *studio_text(const cJSON *app, const char *name)\n{")
                        + function(screen, "static int app_version(")
                        + function(screen, "static void render_app_import(")
                        + function(screen, "bool board_screen_has_unsaved_text(")
                        + function(screen, "static lv_obj_t *home_label(")
                        + section(screen, "static bool is_approval_choice(", "static void add_agent_quota(")
                        + section(screen, "static cJSON *listed_session(", "static void finish_view(")
                        + "static void setup(void) {\n"
                        + section(screen, "    font_small = mageai_cjk_11;", "    font_chat_bold =")
                        + "    lv_obj_t *screen = lv_screen_active();\n"
                        + section(screen, "    choice_overlay = plain(screen);", "    visible_view = VIEW_SESSIONS;")
                        + "}\n")
            for y2 in (0, 1):
                test("choice_ui", handlers, [
                    "-I", lvgl, "-I", ROOT / "managed_components/lvgl__lvgl", "-DLV_CONF_INCLUDE_SIMPLE",
                    f"-DCONFIG_MAGEAI_YIXING_Y2={y2}", MAIN / "es3c40p_strings.c",
                    *sorted((MAIN / "fonts").glob("*.c")), lvgl / "liblvgl.a", "-lm",
                ], [(str(lang),) for lang in range(3)])


if __name__ == "__main__":
    main()
