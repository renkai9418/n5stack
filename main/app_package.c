#include "mageai_app_import.h"

#include <string.h>

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

static const char *string_field(const cJSON *app, const char *name)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(app, name);
    return cJSON_IsString(item) ? item->valuestring : "";
}

bool board_app_package_valid(const cJSON *app)
{
    const char *slug = string_field(app, "slug");
    const char *title = string_field(app, "title");
    const cJSON *version = cJSON_GetObjectItemCaseSensitive(app, "version");
    if (!cJSON_IsObject(app) || !slug[0] || strlen(slug) > 32 || !title[0] || strlen(title) > 72 ||
        strspn(slug, "abcdefghijklmnopqrstuvwxyz0123456789-") != strlen(slug) ||
        !cJSON_IsNumber(version) || version->valueint < 1 || version->valuedouble != version->valueint) return false;
    // cJSON lookups take the first matching key. Reject ambiguous identities and previews.
    const cJSON *item;
    cJSON_ArrayForEach(item, app) {
        if ((!strcmp(item->string, "slug") || !strcmp(item->string, "version") ||
             !strcmp(item->string, "kind") || !strcmp(item->string, "title")) &&
            item != cJSON_GetObjectItemCaseSensitive(app, item->string)) return false;
    }
    const char *kind = string_field(app, "kind");
    if (!strcmp(kind, "page")) {
        const char *content = string_field(app, "content");
        return content[0] && strlen(content) <= 1200;
    }
    if (!strcmp(kind, "tile-stack")) return true;
    if (!strcmp(kind, "merge-2048")) return !strcmp(slug, "mageai-2048");
#if CONFIG_MAGEAI_ES3C40P
    if (!strcmp(kind, "sd-text")) return !strcmp(slug, "mageai-sd-text");
    if (!strcmp(kind, "sd-images")) return !strcmp(slug, "mageai-sd-images");
#endif
    if (!strcmp(kind, "reader")) {
        const cJSON *pages = cJSON_GetObjectItemCaseSensitive(app, "pages");
        const int count = cJSON_GetArraySize(pages);
        if (!cJSON_IsArray(pages) || count < 2 || count > 8) return false;
        const cJSON *page;
        cJSON_ArrayForEach(page, pages) {
            if (!cJSON_IsString(page) || !page->valuestring[0] || strlen(page->valuestring) > 360) return false;
        }
        return true;
    }
    const cJSON *seconds = cJSON_GetObjectItemCaseSensitive(app, "seconds");
    return !strcmp(kind, "timer") && cJSON_IsNumber(seconds) && seconds->valueint >= 5 && seconds->valueint <= 7200;
}

cJSON *board_app_json_parse(char *body, size_t size, bool stored_list)
{
    // Bound recursion before cJSON parses an untrusted package on the device stack.
    if (memchr(body, '\0', size)) return NULL;
    const int max_depth = stored_list ? 9 : 8;
    int depth = 0;
    bool quoted = false;
    for (size_t i = 0; i < size; ++i) {
        const char ch = body[i];
        if (ch == '"') quoted = !quoted;
        else if (quoted && ch == '\\') {
            // A decoded NUL could alias a different app's slug after parsing.
            if (size - i >= 6 && !memcmp(body + i, "\\u0000", 6)) return NULL;
            ++i;
        } else if (!quoted && (ch == '{' || ch == '[') && ++depth > max_depth) return NULL;
        else if (!quoted && (ch == '}' || ch == ']') && --depth < 0) return NULL;
    }
    if (depth || quoted) return NULL;
    body[size] = '\0';
    return cJSON_ParseWithLengthOpts(body, size + 1, NULL, true);
}

static const char *validate_import(const cJSON *app)
{
    if (!cJSON_IsObject(app)) return "json";
    const char *slug = string_field(app, "slug");
    if (slug[0] < 'a' || slug[0] > 'z' || !slug[1] || strlen(slug) > 32 ||
        strspn(slug, "abcdefghijklmnopqrstuvwxyz0123456789-") != strlen(slug)) return "slug";
    const char *title = string_field(app, "title");
    if (!title[0] || strlen(title) > 72) return "title";
    const cJSON *version = cJSON_GetObjectItemCaseSensitive(app, "version");
    if (!cJSON_IsNumber(version) || version->valueint < 1 || version->valueint > 1000000 ||
        version->valuedouble != version->valueint) return "version";
    if (strlen(string_field(app, "description")) > 360) return "description";
    if (!board_app_package_valid(app)) {
        const char *kind = string_field(app, "kind");
        if (!strcmp(kind, "page") || !strcmp(kind, "reader") || !strcmp(kind, "timer")) return "content";
        return "kind";
    }
    return NULL;
}

const char *board_app_package_parse(char *body, size_t size, cJSON **out)
{
    *out = NULL;
    if (!size || size > APP_PACKAGE_BYTES) return "size";
    // Keep the original byte count for the transport limit, including any UTF-8 BOM.
    if (size >= 3 && !memcmp(body, "\xef\xbb\xbf", 3)) {
        body += 3;
        size -= 3;
    }
    cJSON *app = board_app_json_parse(body, size, false);
    const char *error = validate_import(app);
    if (error) cJSON_Delete(app);
    else *out = app;
    return error;
}
