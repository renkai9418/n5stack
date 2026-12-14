#include "sd_media.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp32s3/rom/tjpgd.h"
static void *file_alloc(size_t size) { return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
static void *file_realloc(void *p, size_t size) { return heap_caps_realloc(p, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
#else
#define file_alloc malloc
#define file_realloc realloc
#endif

/* stb_image v2.30, upstream f0569113c93ad095470c54bf34a17b36646bbbb5. */
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_ONLY_BMP
#define STBI_NO_LINEAR
#define STBI_NO_SIMD
#define STBI_MAX_DIMENSIONS 12000
#define STBI_MALLOC(file_size) file_alloc(file_size)
#define STBI_REALLOC(file_ptr, file_size) file_realloc(file_ptr, file_size)
#define STBI_FREE(file_ptr) free(file_ptr)
#include "vendor/stb_image.h"

#define INPUT_PER_PAGE 2048
#define REPLACEMENT 0xfffd
#define TEXT_IO_ERROR UINT32_MAX

static bool accepts(const char *name, bool images)
{
    const char *suffix = strrchr(name, '.');
    if (!suffix) return false;
    static const char *const picture[] = {".jpg", ".jpeg", ".png", ".bmp", NULL};
    static const char *const text[] = {".txt", ".md", ".log", ".csv", ".json", NULL};
    for (const char *const *type = images ? picture : text; *type; ++type) {
        if (!strcasecmp(suffix, *type)) return true;
    }
    return false;
}

static sd_media_status_t list(const sd_media_request_t *req, sd_media_result_t *result)
{
    DIR *dir = opendir(req->path);
    if (!dir) return req->op == SD_LIST_NOTES && errno == ENOENT ? SD_OK : SD_IO;
    const uint64_t skip = (uint64_t)req->page * SD_MEDIA_ENTRIES;
    uint64_t found = 0;
    int error = 0;
    for (;;) {
        errno = 0;
        const struct dirent *entry = readdir(dir);
        if (!entry) { error = errno; break; }
        if (entry->d_name[0] == '.') continue;
        if (strlen(entry->d_name) >= SD_MEDIA_NAME) continue;
        char path[SD_MEDIA_PATH];
        if (snprintf(path, sizeof(path), "%s/%s", req->path, entry->d_name) >= (int)sizeof(path)) continue;
        struct stat info;
        if (stat(path, &info) != 0) continue;
        const bool folder = S_ISDIR(info.st_mode);
        if (req->op == SD_LIST_NOTES) {
            const char *suffix = strrchr(entry->d_name, '.');
            if (folder || !suffix || strcasecmp(suffix, ".txt")) continue;
        }
        if (!folder && (!S_ISREG(info.st_mode) || !accepts(entry->d_name, req->op == SD_LIST_IMAGES))) continue;
        if (found++ < skip) continue;
        if (result->data.list.count == SD_MEDIA_ENTRIES) { result->more = true; break; }
        sd_media_entry_t *item = &result->data.list.items[result->data.list.count++];
        strcpy(item->name, entry->d_name);
        item->directory = folder;
    }
    closedir(dir);
    return error ? SD_IO : SD_OK;
}

static bool note_path(const char *path)
{
    const size_t root = sizeof(SD_NOTES_ROOT "/") - 1;
    if (strncmp(path, SD_NOTES_ROOT "/", root)) return false;
    const char *name = path + root;
    const char *suffix = strrchr(name, '.');
    return name[0] && name[0] != '.' && !strchr(name, '/') && !strchr(name, '\\') &&
        suffix && !strcasecmp(suffix, ".txt");
}

static sd_media_status_t save_note(const sd_media_request_t *req)
{
    if (!req->note || !req->note[0]) return SD_FORMAT;
    if (mkdir(SD_NOTES_ROOT, 0775) != 0 && errno != EEXIST) return SD_IO;
    char temporary[SD_MEDIA_PATH];
    if (snprintf(temporary, sizeof(temporary), "%s.tmp", req->path) >= (int)sizeof(temporary)) return SD_IO;
    struct stat info;
    if (stat(req->path, &info) == 0 || errno != ENOENT) return SD_IO;
    FILE *file = fopen(temporary, "wb");
    if (!file) return SD_IO;
    const size_t size = strlen(req->note);
    bool saved = fwrite(req->note, 1, size, file) == size && fflush(file) == 0 && fsync(fileno(file)) == 0;
    if (fclose(file) != 0) saved = false;
    if (saved && rename(temporary, req->path) == 0) return SD_OK;
    unlink(temporary);
    return SD_IO;
}

static int16_t word(FILE *file, bool little, bool *complete)
{
    const int a = fgetc(file), b = fgetc(file);
    *complete = a != EOF && b != EOF;
    return *complete ? (uint16_t)(little ? a | b << 8 : a << 8 | b) : 0;
}

static uint32_t text_code(FILE *file, int encoding)
{
    if (encoding) {
        bool complete;
        const uint32_t lead = (uint16_t)word(file, encoding == 1, &complete);
        if (!complete) return REPLACEMENT;
        if (lead < 0xd800 || lead > 0xdfff) return lead;
        if (lead >= 0xdc00) return REPLACEMENT;
        const uint32_t tail = (uint16_t)word(file, encoding == 1, &complete);
        if (complete && tail >= 0xdc00 && tail <= 0xdfff) return 0x10000 + ((lead - 0xd800) << 10) + tail - 0xdc00;
        if (complete && fseek(file, -2, SEEK_CUR) != 0) return TEXT_IO_ERROR;
        return REPLACEMENT;
    }
    const int lead = fgetc(file);
    if (lead == EOF) return TEXT_IO_ERROR;
    if (lead < 0x80) return lead;
    const int length = lead >= 0xc2 && lead <= 0xdf ? 2 : lead >= 0xe0 && lead <= 0xef ? 3 :
        lead >= 0xf0 && lead <= 0xf4 ? 4 : 0;
    if (!length) return REPLACEMENT;
    uint32_t value = (uint32_t)lead & (0x7f >> length);
    for (int i = 1; i < length; ++i) {
        const int next = fgetc(file);
        if (next == EOF) return REPLACEMENT;
        if ((next & 0xc0) != 0x80) return ungetc(next, file) == EOF ? TEXT_IO_ERROR : REPLACEMENT;
        value = (value << 6) | (uint32_t)(next & 63);
    }
    if ((length == 3 && value < 0x800) || (length == 4 && value < 0x10000) ||
        value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) return REPLACEMENT;
    return value;
}

static unsigned append_code(char *text, uint32_t ch)
{
    if (ch == '\r') return 0;
    if (ch < ' ' && ch != '\n' && ch != '\t') ch = ' ';
    if (ch < 0x80) { text[0] = ch; return 1; }
    if (ch < 0x800) {
        text[0] = 0xc0 | (ch >> 6);
        text[1] = 0x80 | (ch & 63);
        return 2;
    }
    if (ch < 0x10000) {
        text[0] = 0xe0 | (ch >> 12);
        text[1] = 0x80 | ((ch >> 6) & 63);
        text[2] = 0x80 | (ch & 63);
        return 3;
    }
    text[0] = 0xf0 | (ch >> 18);
    text[1] = 0x80 | ((ch >> 12) & 63);
    text[2] = 0x80 | ((ch >> 6) & 63);
    text[3] = 0x80 | (ch & 63);
    return 4;
}

static sd_media_status_t text_page(FILE *file, uint32_t page, sd_media_result_t *result)
{
    result->more = false;
    result->data.text[0] = '\0';
    if (fseek(file, 0, SEEK_END) != 0) return SD_IO;
    const long length = ftell(file);
    if (length < 0 || fseek(file, 0, SEEK_SET) != 0) return SD_IO;
    unsigned char bom[3] = {0};
    const size_t got = fread(bom, 1, sizeof(bom), file);
    if (ferror(file) || (got < sizeof(bom) && got < (unsigned long)length)) return SD_IO;
    const int encoding = bom[0] == 0xff && bom[1] == 0xfe ? 1 : bom[0] == 0xfe && bom[1] == 0xff ? 2 : 0;
    const unsigned header = encoding ? 2 : bom[0] == 0xef && bom[1] == 0xbb && bom[2] == 0xbf ? 3 : 0;
    const uint64_t start = header + (uint64_t)page * INPUT_PER_PAGE;
    if (start > (unsigned long)length) return SD_FORMAT;
    if (fseek(file, (long)start, SEEK_SET) != 0) return SD_IO;
    if (page > 0 && encoding && start + 2 <= (unsigned long)length) {
        bool complete;
        const uint16_t first = (uint16_t)word(file, encoding == 1, &complete);
        if (!complete || ferror(file)) return SD_IO;
        if ((first < 0xdc00 || first > 0xdfff) && fseek(file, -2, SEEK_CUR) != 0) return SD_IO;
    } else if (page > 0 && !encoding) {
        // A UTF-8 sequence crossing the boundary has at most three trailing bytes.
        for (unsigned i = 0; i < 3 && start + i < (unsigned long)length; ++i) {
            const int first = fgetc(file);
            if (first == EOF) return SD_IO;
            if ((first & 0xc0) != 0x80) {
                if (ungetc(first, file) == EOF) return SD_IO;
                break;
            }
        }
    }
    size_t out = 0;
    const uint64_t end = start + INPUT_PER_PAGE;
    long position = ftell(file);
    if (position < 0 || ferror(file)) return SD_IO;
    while (position < length && (uint64_t)position < end) {
        const uint32_t ch = text_code(file, encoding);
        const long next = ftell(file);
        if (ch == TEXT_IO_ERROR || ferror(file) || next <= position || (feof(file) && next < length)) {
            result->data.text[0] = '\0';
            return SD_IO;
        }
        // Reserve enough room for the largest UTF-8 scalar and the terminator.
        if (sizeof(result->data.text) - out < 5) {
            result->data.text[0] = '\0';
            return SD_TOO_LARGE;
        }
        out += append_code(result->data.text + out, ch);
        position = next;
    }
    result->data.text[out] = '\0';
    result->more = end < (unsigned long)length && position < length;
    return SD_OK;
}

static bool image_buffer(sd_media_result_t *result, unsigned width, unsigned height,
                         unsigned max_width, unsigned max_height)
{
    if (width > max_width) { height = height * max_width / width; width = max_width; }
    if (height > max_height) { width = width * max_height / height; height = max_height; }
    if (!width) width = 1;
    if (!height) height = 1;
    const unsigned stride = (width + 1) & ~1U;
    result->data.image.pixels = file_alloc(stride * height * sizeof(uint16_t));
    if (!result->data.image.pixels) return false;
    result->data.image.width = width;
    result->data.image.height = height;
    result->data.image.stride = stride * sizeof(uint16_t);
    return true;
}

static uint16_t rgb565(const unsigned char *pixel)
{
    return (uint16_t)(((pixel[0] & 0xf8) << 8) | ((pixel[1] & 0xfc) << 3) | (pixel[2] >> 3));
}

#ifdef ESP_PLATFORM
typedef struct {
    FILE *file;
    sd_media_result_t *result;
    unsigned width, height;
} jpeg_io_t;

static UINT jpeg_read(JDEC *decoder, BYTE *out, UINT length)
{
    FILE *file = ((jpeg_io_t *)decoder->device)->file;
    return out ? fread(out, 1, length, file) : fseek(file, length, SEEK_CUR) == 0 ? length : 0;
}

static UINT jpeg_output(JDEC *decoder, void *block, JRECT *rect)
{
    const jpeg_io_t *io = decoder->device;
    const sd_media_result_t *res = io->result;
    const unsigned w = res->data.image.width, h = res->data.image.height;
    const unsigned stride = res->data.image.stride / 2;
    const unsigned line = rect->right - rect->left + 1;
    const unsigned x0 = (rect->left * w + io->width - 1) / io->width;
    const unsigned y0 = (rect->top * h + io->height - 1) / io->height;
    const unsigned x1 = ((rect->right + 1) * w + io->width - 1) / io->width;
    const unsigned y1 = ((rect->bottom + 1) * h + io->height - 1) / io->height;
    const unsigned char *rgb = block;
    for (unsigned y = y0; y < y1 && y < h; ++y) {
        for (unsigned x = x0; x < x1 && x < w; ++x) {
            unsigned index = (y * io->height / h - rect->top) * line + x * io->width / w - rect->left;
            res->data.image.pixels[y * stride + x] = rgb565(rgb + index * 3);
        }
    }
    return 1;
}

static sd_media_status_t jpeg_large(FILE *file, const sd_media_request_t *req, sd_media_result_t *result)
{
    JDEC decoder;
    jpeg_io_t io = {.file = file, .result = result};
    void *pool = file_alloc(8192);
    if (!pool) return SD_NO_MEMORY;
    sd_media_status_t status = SD_FORMAT;
    if (jd_prepare(&decoder, jpeg_read, pool, 8192, &io) == JDR_OK && decoder.width && decoder.height) {
        const unsigned w = decoder.width, h = decoder.height;
        if (w > 12000 || h > 12000 || (uint64_t)w * h > 80000000) status = SD_TOO_LARGE;
        else if (!image_buffer(result, w, h, req->width, req->height)) status = SD_NO_MEMORY;
        else {
            unsigned scale = 0;
            while (scale < 3 && (w >> (scale + 1)) >= result->data.image.width &&
                   (h >> (scale + 1)) >= result->data.image.height) ++scale;
            io.width = w >> scale;
            io.height = h >> scale;
            if (jd_decomp(&decoder, jpeg_output, scale) == JDR_OK) status = SD_OK;
            else {
                free(result->data.image.pixels);
                result->data.image.pixels = NULL;
            }
        }
    }
    free(pool);
    return status;
}
#endif

static sd_media_status_t picture(FILE *file, const sd_media_request_t *req, sd_media_result_t *result)
{
    int width, height, channels;
    const int first = fgetc(file), second = fgetc(file);
    rewind(file);
    if (!((first == 0xff && second == 0xd8) || (first == 0x89 && second == 'P') ||
          (first == 'B' && second == 'M'))) return SD_FORMAT;
#ifdef ESP_PLATFORM
    if (first == 0xff) {
        const sd_media_status_t status = jpeg_large(file, req, result);
        if (status != SD_FORMAT) return status;
        rewind(file);
    }
#endif
    if (!stbi_info_from_file(file, &width, &height, &channels)) return SD_FORMAT;
    // The full-frame PNG, BMP, and progressive JPEG decoders need room for their working buffers.
    if ((uint64_t)width * height > 1600000) return SD_TOO_LARGE;
    unsigned char *rgb = stbi_load_from_file(file, &width, &height, &channels, 3);
    if (!rgb) return SD_FORMAT;
    const bool allocated = image_buffer(result, width, height, req->width, req->height);
    if (allocated) {
        const unsigned w = result->data.image.width, h = result->data.image.height;
        const unsigned stride = result->data.image.stride / 2;
        for (unsigned y = 0; y < h; ++y) {
            for (unsigned x = 0; x < w; ++x) {
                const size_t index = ((y * height / h) * width + x * width / w) * 3;
                result->data.image.pixels[y * stride + x] = rgb565(rgb + index);
            }
        }
    }
    stbi_image_free(rgb);
    return allocated ? SD_OK : SD_NO_MEMORY;
}

void sd_media_read(const sd_media_request_t *req, sd_media_result_t *result)
{
    if (req->op == SD_LIST_NOTES && strcmp(req->path, SD_NOTES_ROOT)) {
        result->status = SD_FORMAT;
        return;
    }
    if (req->op == SD_LIST_TEXT || req->op == SD_LIST_IMAGES || req->op == SD_LIST_NOTES) {
        result->status = list(req, result);
        return;
    }
    if (req->op == SD_SAVE_NOTE || req->op == SD_READ_NOTE || req->op == SD_DELETE_NOTE) {
        if (!note_path(req->path)) {
            result->status = SD_FORMAT;
            return;
        }
        if (req->op == SD_SAVE_NOTE) {
            result->status = save_note(req);
            return;
        }
        if (req->op == SD_DELETE_NOTE) {
            result->status = unlink(req->path) == 0 ? SD_OK : SD_IO;
            return;
        }
    }
    FILE *file = fopen(req->path, "rb");
    if (!file) {
        result->status = SD_IO;
        return;
    }
    result->status = req->op == SD_READ_TEXT || req->op == SD_READ_NOTE ?
        text_page(file, req->page, result) : picture(file, req, result);
    fclose(file);
}
