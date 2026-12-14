#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

// Simulate card removal even on hosts that cannot manufacture a failing FILE.
static long fail_at = -1;
static long shorten_at = -1;
static int failures;
static int read_byte(FILE *file)
{
    if (shorten_at >= 0 && ftell(file) == shorten_at) {
        assert(ftruncate(fileno(file), shorten_at) == 0);
        shorten_at = -1;
    }
    if (fail_at >= 0 && ftell(file) >= fail_at) {
        assert(++failures <= 2); // A UTF-16 word may attempt two byte reads.
        return EOF;
    }
    return fgetc(file);
}
#undef fgetc
#define fgetc read_byte
#include "../main/sd_media_file.c"
#undef fgetc

static FILE *fixture(const void *bytes, size_t size)
{
    FILE *file = tmpfile();
    assert(file && setvbuf(file, NULL, _IONBF, 0) == 0 && fwrite(bytes, 1, size, file) == size);
    return file;
}

int main(void)
{
    sd_media_result_t page = {0};
    FILE *file = fixture("abcdef", 6);
    fail_at = 2;
    assert(text_page(file, 0, &page) == SD_IO && failures == 1 && !page.more && !page.data.text[0]);
    fclose(file);
    file = fixture("\xff\xfe""a\0b\0", 6);
    fail_at = 4;
    failures = 0;
    assert(text_page(file, 0, &page) == SD_IO && failures && !page.more);
    fclose(file);
    fail_at = -1;
    file = fixture("a\xe2\x82\xacZ", 5);
    shorten_at = 2;
    assert(text_page(file, 0, &page) == SD_IO && !page.more && !page.data.text[0]);
    fclose(file);

    char input[INPUT_PER_PAGE + 10];
    memset(input, 'x', INPUT_PER_PAGE - 1);
    memcpy(input + INPUT_PER_PAGE - 1, "\xf0\x9f\x98\x80Z", 5);
    file = fixture(input, INPUT_PER_PAGE + 4);
    assert(text_page(file, 0, &page) == SD_OK && page.more);
    assert(!strcmp(page.data.text + INPUT_PER_PAGE - 1, "\xf0\x9f\x98\x80"));
    assert(text_page(file, 1, &page) == SD_OK && !page.more && !strcmp(page.data.text, "Z"));
    fclose(file);

    for (int little = 0; little <= 1; ++little) {
        input[0] = little ? 0xff : 0xfe;
        input[1] = little ? 0xfe : 0xff;
        for (int i = 2; i < INPUT_PER_PAGE; i += 2) {
            input[i + little] = 0;
            input[i + !little] = 'x';
        }
        memcpy(input + INPUT_PER_PAGE, little ? "\x3d\xd8\x00\xdeZ\0" : "\xd8\x3d\xde\x00\0Z", 6);
        file = fixture(input, INPUT_PER_PAGE + 6);
        assert(text_page(file, 0, &page) == SD_OK && page.more);
        assert(!strcmp(page.data.text + INPUT_PER_PAGE / 2 - 1, "\xf0\x9f\x98\x80"));
        assert(text_page(file, 1, &page) == SD_OK && !page.more && !strcmp(page.data.text, "Z"));
        fclose(file);
    }

    memset(input, 0xff, sizeof(input));
    file = fixture(input, sizeof(input));
    assert(text_page(file, 0, &page) == SD_OK && page.more);
    assert(strlen(page.data.text) == INPUT_PER_PAGE * 3);
    fclose(file);
    file = fixture("a\xe2\x82", 3);
    assert(text_page(file, 0, &page) == SD_OK && !strcmp(page.data.text, "a\xef\xbf\xbd"));
    fclose(file);
    return 0;
}
