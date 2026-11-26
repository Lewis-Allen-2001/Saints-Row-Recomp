// Decrypts/decompresses an XEX with XenonUtils, writes the flat image, and finds the
// register save/restore helpers XenonRecomp needs (patterns from the XenonRecomp README).
#include <image.h>
#include <file.h>
#include <cstdio>
#include <cstring>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <vector>

struct Pat { const char* name; std::vector<uint8_t> bytes; };

int main(int argc, char** argv)
{
    if (argc < 3) { printf("usage: xexdump <default.xex> <out.bin>\n"); return 1; }
    auto file = LoadFile(argv[1]);
    if (file.empty()) { printf("ERROR: could not read %s\n", argv[1]); return 1; }
    Image img = Image::ParseImage(file.data(), file.size());
    if (!img.data || img.size == 0) { printf("ERROR: could not load the XEX\n"); return 1; }

    if (strcmp(argv[2], "--peek") == 0)
    {
        // xexdump default.xex --peek <addr> <len> [<addr> <len> ...]: hex dump to stdout
        for (int a = 3; a + 1 < argc; a += 2)
        {
            size_t addr = strtoull(argv[a], nullptr, 16), len = strtoull(argv[a + 1], nullptr, 16);
            if (addr < img.base || addr + len > img.base + img.size) { printf("out of range: %s\n", argv[a]); continue; }
            const uint8_t* q = img.data.get() + (addr - img.base);
            for (size_t i = 0; i < len; i += 16)
            {
                printf("%08zX:", addr + i);
                for (size_t j = i; j < i + 16 && j < len; j++) printf(" %02X", q[j]);
                printf("\n");
            }
        }
        return 0;
    }

    FILE* out = fopen(argv[2], "wb");
    if (!out) { printf("ERROR: could not create %s: %s\n", argv[2], strerror(errno)); return 1; }
    errno = 0;
    size_t written = fwrite(img.data.get(), 1, img.size, out);
    int werr = errno;
    fclose(out);
    fprintf(stderr, "image base 0x%zX size 0x%X entry 0x%zX, wrote %zu bytes -> %s\n", img.base, img.size, img.entry_point, written, argv[2]);
    if (written != img.size) { printf("ERROR: only wrote %zu of %u bytes: %s\n", written, img.size, strerror(werr)); return 1; }

    const Pat pats[] = {
        {"restgprlr_14_address", {0xe9,0xc1,0xff,0x68}},
        {"savegprlr_14_address", {0xf9,0xc1,0xff,0x68}},
        {"restfpr_14_address",   {0xc9,0xcc,0xff,0x70}},
        {"savefpr_14_address",   {0xd9,0xcc,0xff,0x70}},
        {"restvmx_14_address",   {0x39,0x60,0xfe,0xe0,0x7d,0xcb,0x60,0xce}},
        {"savevmx_14_address",   {0x39,0x60,0xfe,0xe0,0x7d,0xcb,0x61,0xce}},
        {"restvmx_64_address",   {0x39,0x60,0xfc,0x00,0x10,0x0b,0x60,0xcb}},
        {"savevmx_64_address",   {0x39,0x60,0xfc,0x00,0x10,0x0b,0x61,0xcb}},
    };
    int missing = 0;
    for (const auto& p : pats)
    {
        size_t found = 0;
        for (const auto& s : img.sections)
        {
            if (!(s.flags & SectionFlags_Code) || found) continue;
            for (uint32_t i = 0; i + p.bytes.size() <= s.size; i += 4)
                if (memcmp(s.data + i, p.bytes.data(), p.bytes.size()) == 0) { found = s.base + i; break; }
        }
        if (found) printf("%s = 0x%zX\n", p.name, found);
        else { fprintf(stderr, "not found: %s\n", p.name); missing++; }
    }
    return missing ? 2 : 0;
}
