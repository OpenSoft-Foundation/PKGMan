/*
 * pkgman - system package manager for UCS
 *
 * A native freestanding C port of Auro 1.6.1
 * (https://github.com/EliCJonas/auro), adapted to UCShell and the UCS
 * read-only system partition.
 *
 * Original Auro is Copyright (c) 2026 Eli Jonas and distributed under the
 * MIT License:
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 *
 * UCS adaptations:
 *   - Package archives and descriptors are read from the UCS filesystem.
 *   - .keg/.aro archives use the Auro ZIP layout with uncompressed entries.
 *   - Installed packages and manifests live in the kernel heap until UCS has
 *     a writable filesystem.
 *   - HTTP(S) commands report that networking is unavailable instead of
 *     invoking wget.
 */

#include <ucs/pkgman.h>
#include <ucs/fs.h>
#include <ucs/heap.h>
#include <ucs/string.h>
#include <ucs/kprintf.h>
#include <ucs/console.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PKGMAN_VERSION "1.6.1"
#define PKGMAN_PROGRAM_NAME "pkgman"
#define PKGMAN_DEFAULT_REPO_NAME "default"
#define PKGMAN_DEFAULT_REPO_URL "https://aurorepo.runbsd.io/pkgs"

#define PKGMAN_NAME_MAX 64
#define PKGMAN_REPO_NAME_MAX 32
#define PKGMAN_REPO_URL_MAX 192
#define PKGMAN_PATH_MAX 160
#define PKGMAN_MAX_DEPS 8
#define PKGMAN_MAX_REPOS 8
#define PKGMAN_MAX_FILES_PER_PACKAGE 128
#define PKGMAN_MAX_ZIP_ENTRIES 512

struct pkg_file {
    struct pkg_file *next;
    uint32_t size;
    char path[PKGMAN_PATH_MAX];
};

struct pkg_entry {
    struct pkg_entry *next;
    struct pkg_file *files;
    size_t file_count;
    bool tracked;
    char name[PKGMAN_NAME_MAX];
};

struct pkg_repo {
    char name[PKGMAN_REPO_NAME_MAX];
    char url[PKGMAN_REPO_URL_MAX];
};

struct pkg_descriptor {
    char name[PKGMAN_NAME_MAX];
    char version[32];
    char author[64];
    char description[128];
    char url[PKGMAN_REPO_URL_MAX];
    char checksum[65];
    char deps[PKGMAN_MAX_DEPS][PKGMAN_NAME_MAX];
    size_t dep_count;
    bool has_checksum;
};

static struct pkg_entry *g_installed;
static size_t g_installed_count;
static struct pkg_repo g_repos[PKGMAN_MAX_REPOS];
static size_t g_repo_count;
static bool g_insecure;

/* ------------------------------------------------------------------------- */
/* Small string/path helpers                                                 */

static bool pm_copy(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0 || !src)
        return false;
    size_t len = strlen(src);
    if (len >= cap)
        return false;
    memcpy(dst, src, len + 1);
    return true;
}

static bool pm_copy_n(char *dst, size_t cap, const char *src, size_t len)
{
    if (!dst || cap == 0 || !src || len >= cap)
        return false;
    memcpy(dst, src, len);
    dst[len] = '\0';
    return true;
}

static char pm_lower(char c)
{
    if (c >= 'A' && c <= 'Z')
        return (char)(c - 'A' + 'a');
    return c;
}

static bool pm_lower_copy(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0 || !src)
        return false;
    size_t len = strlen(src);
    if (len >= cap)
        return false;
    for (size_t i = 0; i <= len; i++)
        dst[i] = pm_lower(src[i]);
    return true;
}

static bool pm_ends_with(const char *s, const char *suffix)
{
    if (!s || !suffix)
        return false;
    size_t slen = strlen(s);
    size_t xlen = strlen(suffix);
    return slen >= xlen && strcmp(s + slen - xlen, suffix) == 0;
}

static const char *pm_basename(const char *path)
{
    if (!path)
        return "";
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static bool pm_valid_pkg_name(const char *s)
{
    if (!s || !s[0])
        return false;
    size_t len = strlen(s);
    if (len >= PKGMAN_NAME_MAX)
        return false;
    if (strcmp(s, ".") == 0 || strcmp(s, "..") == 0)
        return false;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-'))
            return false;
    }
    return true;
}

static bool pm_valid_repo_name(const char *s)
{
    if (!s || !s[0])
        return false;
    size_t len = strlen(s);
    if (len >= PKGMAN_REPO_NAME_MAX)
        return false;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    }
    return true;
}

static bool pm_eq_ci(const char *a, const char *b)
{
    while (*a && *b) {
        if (pm_lower(*a) != pm_lower(*b))
            return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

/* ------------------------------------------------------------------------- */
/* In-memory installed package store                                         */

static void pm_free_entry(struct pkg_entry *pkg)
{
    if (!pkg)
        return;
    struct pkg_file *f = pkg->files;
    while (f) {
        struct pkg_file *next = f->next;
        kfree(f);
        f = next;
    }
    kfree(pkg);
}

static struct pkg_entry *pm_find_package(const char *name)
{
    for (struct pkg_entry *p = g_installed; p; p = p->next) {
        if (strcmp(p->name, name) == 0)
            return p;
    }
    return NULL;
}

static struct pkg_entry *pm_unlink_package(const char *name)
{
    struct pkg_entry **link = &g_installed;
    while (*link) {
        struct pkg_entry *p = *link;
        if (strcmp(p->name, name) == 0) {
            *link = p->next;
            if (p->tracked && g_installed_count > 0)
                g_installed_count--;
            return p;
        }
        link = &p->next;
    }
    return NULL;
}

static struct pkg_file *pm_make_file(const char *path, uint32_t size)
{
    struct pkg_file *file = kcalloc(1, sizeof(*file));
    if (!file)
        return NULL;
    if (!pm_copy(file->path, sizeof(file->path), path)) {
        kfree(file);
        return NULL;
    }
    file->size = size;
    return file;
}

/* ------------------------------------------------------------------------- */
/* ZIP reader for Auro .keg/.aro archives                                    */

struct zip_entry {
    char *name;
    size_t name_len;
    uint16_t flags;
    uint16_t method;
    uint32_t crc;
    uint32_t comp_size;
    uint32_t size;
    uint32_t local_off;
};

struct zip_archive {
    const uint8_t *data;
    size_t len;
    struct zip_entry *entries;
    size_t count;
};

static uint16_t pm_rd16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t pm_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void zip_free(struct zip_archive *z)
{
    if (!z)
        return;
    if (z->entries) {
        for (size_t i = 0; i < z->count; i++)
            kfree(z->entries[i].name);
        kfree(z->entries);
    }
    z->entries = NULL;
    z->count = 0;
}

static const char *zip_parse(const uint8_t *data, size_t len,
                             struct zip_archive *z)
{
    memset(z, 0, sizeof(*z));
    z->data = data;
    z->len = len;

    if (len < 22)
        return "archive is too small";
    if (len > 0xFFFFFFFFu)
        return "archive is too large";

    size_t min = len > 22 + 65535 ? len - (22 + 65535) : 0;
    size_t pos = len - 22;
    bool found = false;
    for (;;) {
        if (pm_rd32(data + pos) == 0x06054b50u &&
            pos + 22 + pm_rd16(data + pos + 20) == len) {
            found = true;
            break;
        }
        if (pos == min)
            break;
        pos--;
    }
    if (!found)
        return "missing ZIP end-of-central-directory";

    uint16_t disk_entries = pm_rd16(data + pos + 8);
    uint16_t total_entries = pm_rd16(data + pos + 10);
    uint32_t cd_size = pm_rd32(data + pos + 12);
    uint32_t cd_off = pm_rd32(data + pos + 16);
    if (disk_entries != total_entries)
        return "multi-disk archives are not supported";
    if (total_entries == 0)
        return "package archive is empty";
    if (total_entries > PKGMAN_MAX_ZIP_ENTRIES)
        return "too many archive entries";
    if ((size_t)cd_off > len || (size_t)cd_size > len - (size_t)cd_off)
        return "invalid central directory";

    z->entries = kcalloc(total_entries, sizeof(*z->entries));
    if (!z->entries)
        return "out of memory";
    z->count = total_entries;

    size_t cur = cd_off;
    size_t cd_end = (size_t)cd_off + (size_t)cd_size;
    for (size_t i = 0; i < total_entries; i++) {
        if (cur > cd_end || cd_end - cur < 46 ||
            pm_rd32(data + cur) != 0x02014b50u) {
            zip_free(z);
            return "invalid central directory entry";
        }
        struct zip_entry *e = &z->entries[i];
        e->flags = pm_rd16(data + cur + 8);
        e->method = pm_rd16(data + cur + 10);
        e->crc = pm_rd32(data + cur + 16);
        e->comp_size = pm_rd32(data + cur + 20);
        e->size = pm_rd32(data + cur + 24);
        uint16_t name_len = pm_rd16(data + cur + 28);
        uint16_t extra_len = pm_rd16(data + cur + 30);
        uint16_t comment_len = pm_rd16(data + cur + 32);
        e->local_off = pm_rd32(data + cur + 42);

        size_t entry_len = 46u + (size_t)name_len + extra_len + comment_len;
        if (entry_len > cd_end - cur || name_len == 0) {
            zip_free(z);
            return "truncated central directory entry";
        }
        if (e->comp_size == 0xFFFFFFFFu || e->size == 0xFFFFFFFFu ||
            e->local_off == 0xFFFFFFFFu) {
            zip_free(z);
            return "ZIP64 archives are not supported";
        }

        const char *name_bytes = (const char *)(data + cur + 46);
        for (size_t j = 0; j < name_len; j++) {
            if (name_bytes[j] == '\0') {
                zip_free(z);
                return "invalid NUL in archive entry name";
            }
        }
        e->name = kmalloc((size_t)name_len + 1);
        if (!e->name) {
            zip_free(z);
            return "out of memory";
        }
        memcpy(e->name, name_bytes, name_len);
        e->name[name_len] = '\0';
        e->name_len = name_len;

        cur += entry_len;
    }
    return NULL;
}

/* Standard ZIP CRC-32 (reflected polynomial 0xEDB88320), nibble table. */
static uint32_t zip_crc32(const uint8_t *data, size_t len)
{
    static const uint32_t table[16] = {
        0x00000000u, 0x1db71064u, 0x3b6e20c8u, 0x26d930acu,
        0x76dc4190u, 0x6b6b51f4u, 0x4db26158u, 0x5005713cu,
        0xedb88320u, 0xf00f9344u, 0xd6d6a3e8u, 0xcb61b38cu,
        0x9b64c2b0u, 0x86d3d2d4u, 0xa00ae278u, 0xbdbdf21cu,
    };
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        crc = (crc >> 4) ^ table[crc & 0x0fu];
        crc = (crc >> 4) ^ table[crc & 0x0fu];
    }
    return crc ^ 0xffffffffu;
}

static bool zip_entry_data(const struct zip_archive *z,
                           const struct zip_entry *e,
                           const uint8_t **out, size_t *out_len,
                           const char **reason)
{
    if (e->flags & 0x0001u) {
        *reason = "encrypted archive entries are not supported";
        return false;
    }
    if (e->method != 0 || e->comp_size != e->size) {
        *reason = "compressed archive entries are not supported (use ZIP_STORED)";
        return false;
    }
    if ((size_t)e->local_off > z->len || z->len - e->local_off < 30) {
        *reason = "invalid local file header";
        return false;
    }
    const uint8_t *local = z->data + e->local_off;
    if (pm_rd32(local) != 0x04034b50u) {
        *reason = "invalid local file header";
        return false;
    }
    uint16_t name_len = pm_rd16(local + 26);
    uint16_t extra_len = pm_rd16(local + 28);
    size_t data_off = (size_t)e->local_off + 30u + name_len + extra_len;
    if (data_off > z->len || e->size > z->len - data_off) {
        *reason = "truncated archive entry";
        return false;
    }
    if (zip_crc32(z->data + data_off, e->size) != e->crc) {
        *reason = "CRC mismatch";
        return false;
    }
    *out = z->data + data_off;
    *out_len = e->size;
    return true;
}

static bool zip_find_root(const struct zip_archive *z,
                          char *root, size_t root_cap)
{
    size_t best_len = (size_t)-1;
    const char *best = NULL;
    static const char marker[] = "keg-name.txt";
    size_t marker_len = sizeof(marker) - 1;

    for (size_t i = 0; i < z->count; i++) {
        const struct zip_entry *e = &z->entries[i];
        if (e->name_len == marker_len &&
            strncmp(e->name, marker, marker_len) == 0) {
            root[0] = '\0';
            return true;
        }
        if (e->name_len > marker_len &&
            strncmp(e->name + e->name_len - marker_len, marker, marker_len) == 0 &&
            e->name[e->name_len - marker_len - 1] == '/') {
            size_t prefix_len = e->name_len - marker_len;
            if (prefix_len < best_len) {
                best_len = prefix_len;
                best = e->name;
            }
        }
    }
    if (!best) {
        root[0] = '\0';
        return false;
    }
    if (best_len >= root_cap)
        return false;
    memcpy(root, best, best_len);
    root[best_len] = '\0';
    return true;
}

static bool pm_valid_relative_path(const char *s, size_t len)
{
    if (len == 0 || len >= PKGMAN_PATH_MAX - 16)
        return false;
    if (s[0] == '/' || s[len - 1] == '/')
        return false;

    size_t start = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || s[i] == '/') {
            size_t comp_len = i - start;
            if (comp_len == 0)
                return false;
            if (comp_len == 1 && s[start] == '.')
                return false;
            if (comp_len == 2 && s[start] == '.' && s[start + 1] == '.')
                return false;
            start = i + 1;
            continue;
        }
        unsigned char c = (unsigned char)s[i];
        if (c == '\\' || c < 0x20 || c == 0x7f)
            return false;
    }
    return true;
}

static bool pm_extract_keg_name(const uint8_t *data, size_t len,
                                char *out, size_t cap)
{
    size_t start = 0;
    size_t end = len;
    for (size_t i = 0; i < len; i++) {
        if (data[i] == '\0')
            return false;
    }
    while (start < end &&
           (data[start] == ' ' || data[start] == '\t' ||
            data[start] == '\r' || data[start] == '\n'))
        start++;
    while (end > start &&
           (data[end - 1] == ' ' || data[end - 1] == '\t' ||
            data[end - 1] == '\r' || data[end - 1] == '\n'))
        end--;
    if (!pm_copy_n(out, cap, (const char *)data + start, end - start))
        return false;
    return pm_valid_pkg_name(out);
}

static bool pm_build_manifest(struct pkg_entry *pkg,
                              const struct zip_archive *z,
                              const char *root,
                              const char *display_path)
{
    size_t root_len = strlen(root);
    static const char marker[] = "keg-name.txt";
    size_t marker_len = sizeof(marker) - 1;

    for (size_t i = 0; i < z->count; i++) {
        const struct zip_entry *e = &z->entries[i];
        if (e->name_len == 0 || e->name[e->name_len - 1] == '/')
            continue;   /* directory entry */
        if (root_len > 0) {
            if (e->name_len < root_len ||
                strncmp(e->name, root, root_len) != 0)
                continue;   /* outside the package root */
        }
        const char *rel = e->name + root_len;
        size_t rel_len = e->name_len - root_len;
        if (rel_len == 0)
            continue;
        if (rel_len == marker_len &&
            strncmp(rel, marker, marker_len) == 0)
            continue;
        if (!pm_valid_relative_path(rel, rel_len)) {
            kprintf("Error: Invalid path in %s: %s\n", display_path, rel);
            return false;
        }

        const char *slash = strchr(rel, '/');
        size_t first_len = slash ? (size_t)(slash - rel) : rel_len;
        const char *sub = slash ? slash + 1 : NULL;
        size_t sub_len = slash ? rel_len - first_len - 1 : 0;
        char dest[PKGMAN_PATH_MAX];
        dest[0] = '\0';

        if (!slash) {
            /* Top-level files become binaries in /bin. */
            if (!pm_copy(dest, sizeof(dest), "/bin/") ||
                strlen(dest) + rel_len >= sizeof(dest)) {
                kprintf("Error: Package path too long in %s\n", display_path);
                return false;
            }
            strcpy(dest + strlen(dest), rel);
        } else if (first_len == 4 && strncmp(rel, "data", 4) == 0) {
            if (!pm_copy(dest, sizeof(dest), "/data/") ||
                strlen(dest) + sub_len >= sizeof(dest)) {
                kprintf("Error: Package path too long in %s\n", display_path);
                return false;
            }
            memcpy(dest + strlen(dest), sub, sub_len);
            dest[strlen("/data/") + sub_len] = '\0';
        } else if (first_len == 3 && strncmp(rel, "lib", 3) == 0) {
            if (!pm_copy(dest, sizeof(dest), "/lib/") ||
                strlen(dest) + sub_len >= sizeof(dest)) {
                kprintf("Error: Package path too long in %s\n", display_path);
                return false;
            }
            memcpy(dest + strlen(dest), sub, sub_len);
            dest[strlen("/lib/") + sub_len] = '\0';
        } else if (first_len == 7 && strncmp(rel, "desktop", 7) == 0) {
            if (!pm_copy(dest, sizeof(dest), "/desktop/") ||
                strlen(dest) + sub_len >= sizeof(dest)) {
                kprintf("Error: Package path too long in %s\n", display_path);
                return false;
            }
            memcpy(dest + strlen(dest), sub, sub_len);
            dest[strlen("/desktop/") + sub_len] = '\0';
        } else if (first_len == 5 && strncmp(rel, "icons", 5) == 0) {
            if (!pm_copy(dest, sizeof(dest), "/icons/") ||
                strlen(dest) + sub_len >= sizeof(dest)) {
                kprintf("Error: Package path too long in %s\n", display_path);
                return false;
            }
            memcpy(dest + strlen(dest), sub, sub_len);
            dest[strlen("/icons/") + sub_len] = '\0';
        } else {
            /* Unknown top-level directory: Auro ignores it too. */
            continue;
        }

        const uint8_t *file_data = NULL;
        size_t file_len = 0;
        const char *reason = NULL;
        if (!zip_entry_data(z, e, &file_data, &file_len, &reason)) {
            kprintf("Error: Failed to extract %s: %s\n", display_path, reason);
            return false;
        }
        (void)file_data;
        if (file_len > 0xFFFFFFFFu) {
            kprintf("Error: Package file too large in %s\n", display_path);
            return false;
        }
        struct pkg_file *file = pm_make_file(dest, (uint32_t)file_len);
        if (!file) {
            kprintf("Error: Out of memory installing %s\n", display_path);
            return false;
        }
        file->next = pkg->files;
        pkg->files = file;
        pkg->file_count++;
        if (pkg->file_count > PKGMAN_MAX_FILES_PER_PACKAGE) {
            kprintf("Error: Too many files in %s\n", display_path);
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/* SHA-256 for .ikeg checksum verification                                   */

struct sha256_ctx {
    uint32_t state[8];
    uint64_t total;
    uint8_t buf[64];
    size_t buf_len;
};

static uint32_t sha_rotr(uint32_t x, uint32_t n)
{
    return (x >> n) | (x << (32 - n));
}

static const uint32_t sha_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static uint32_t sha_rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void sha_transform(struct sha256_ctx *ctx, const uint8_t block[64])
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = sha_rd_be32(block + i * 4);
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = sha_rotr(w[i - 15], 7) ^ sha_rotr(w[i - 15], 18) ^
                      (w[i - 15] >> 3);
        uint32_t s1 = sha_rotr(w[i - 2], 17) ^ sha_rotr(w[i - 2], 19) ^
                      (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = ctx->state[0], b = ctx->state[1];
    uint32_t c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5];
    uint32_t g = ctx->state[6], h = ctx->state[7];

    for (int i = 0; i < 64; i++) {
        uint32_t s1 = sha_rotr(e, 6) ^ sha_rotr(e, 11) ^ sha_rotr(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + s1 + ch + sha_k[i] + w[i];
        uint32_t s0 = sha_rotr(a, 2) ^ sha_rotr(a, 13) ^ sha_rotr(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = s0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

static void sha256_init(struct sha256_ctx *ctx)
{
    ctx->state[0] = 0x6a09e667u;
    ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u;
    ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu;
    ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu;
    ctx->state[7] = 0x5be0cd19u;
    ctx->total = 0;
    ctx->buf_len = 0;
}

static void sha256_update(struct sha256_ctx *ctx, const uint8_t *data,
                          size_t len)
{
    ctx->total += len;
    while (len > 0) {
        size_t space = 64 - ctx->buf_len;
        size_t chunk = len < space ? len : space;
        memcpy(ctx->buf + ctx->buf_len, data, chunk);
        ctx->buf_len += chunk;
        data += chunk;
        len -= chunk;
        if (ctx->buf_len == 64) {
            sha_transform(ctx, ctx->buf);
            ctx->buf_len = 0;
        }
    }
}

static void sha256_final(struct sha256_ctx *ctx, uint8_t out[32])
{
    uint64_t bits = ctx->total * 8;
    ctx->buf[ctx->buf_len++] = 0x80;
    if (ctx->buf_len > 56) {
        while (ctx->buf_len < 64)
            ctx->buf[ctx->buf_len++] = 0;
        sha_transform(ctx, ctx->buf);
        ctx->buf_len = 0;
    }
    while (ctx->buf_len < 56)
        ctx->buf[ctx->buf_len++] = 0;
    for (int i = 0; i < 8; i++)
        ctx->buf[56 + i] = (uint8_t)(bits >> (56 - i * 8));
    sha_transform(ctx, ctx->buf);

    for (int i = 0; i < 8; i++) {
        out[i * 4] = (uint8_t)(ctx->state[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(ctx->state[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(ctx->state[i] >> 8);
        out[i * 4 + 3] = (uint8_t)ctx->state[i];
    }
}

static void sha256_hex(const uint8_t *data, size_t len, char out[65])
{
    static const char hex[] = "0123456789abcdef";
    struct sha256_ctx ctx;
    uint8_t digest[32];
    sha256_init(&ctx);
    sha256_update(&ctx, data, len);
    sha256_final(&ctx, digest);
    for (int i = 0; i < 32; i++) {
        out[i * 2] = hex[(digest[i] >> 4) & 0xf];
        out[i * 2 + 1] = hex[digest[i] & 0xf];
    }
    out[64] = '\0';
}

/* ------------------------------------------------------------------------- */
/* Minimal JSON reader for .ikeg/.iaro descriptors                           */

struct json_reader {
    const char *s;
    size_t len;
    size_t pos;
};

static void json_ws(struct json_reader *r)
{
    while (r->pos < r->len) {
        char c = r->s[r->pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
            r->pos++;
        else
            break;
    }
}

static int json_hex(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static bool json_emit(char *out, size_t cap, size_t *len, char c)
{
    if (!out)
        return true;
    if (*len + 1 >= cap)
        return false;
    out[(*len)++] = c;
    return true;
}

static bool json_string(struct json_reader *r, char *out, size_t cap)
{
    json_ws(r);
    if (r->pos >= r->len || r->s[r->pos] != '"')
        return false;
    r->pos++;
    size_t n = 0;
    while (r->pos < r->len) {
        unsigned char c = (unsigned char)r->s[r->pos++];
        if (c == '"') {
            if (out)
                out[n] = '\0';
            return true;
        }
        if (c < 0x20)
            return false;
        if (c != '\\') {
            if (!json_emit(out, cap, &n, (char)c))
                return false;
            continue;
        }
        if (r->pos >= r->len)
            return false;
        char esc = r->s[r->pos++];
        char decoded;
        switch (esc) {
        case '"': decoded = '"'; break;
        case '\\': decoded = '\\'; break;
        case '/': decoded = '/'; break;
        case 'b': decoded = '\b'; break;
        case 'f': decoded = '\f'; break;
        case 'n': decoded = '\n'; break;
        case 'r': decoded = '\r'; break;
        case 't': decoded = '\t'; break;
        case 'u': {
            if (r->len - r->pos < 4)
                return false;
            uint32_t cp = 0;
            for (int i = 0; i < 4; i++) {
                int h = json_hex(r->s[r->pos++]);
                if (h < 0)
                    return false;
                cp = (cp << 4) | (uint32_t)h;
            }
            decoded = cp <= 0x7f ? (char)cp : '?';
            break;
        }
        default:
            return false;
        }
        if (!json_emit(out, cap, &n, decoded))
            return false;
    }
    return false;
}

static bool json_skip_value(struct json_reader *r, int depth);

static bool json_skip_number(struct json_reader *r)
{
    size_t start = r->pos;
    if (r->pos < r->len && r->s[r->pos] == '-')
        r->pos++;
    size_t digits = 0;
    while (r->pos < r->len && r->s[r->pos] >= '0' && r->s[r->pos] <= '9') {
        r->pos++;
        digits++;
    }
    if (digits == 0)
        return false;
    if (r->pos < r->len && r->s[r->pos] == '.') {
        r->pos++;
        size_t frac = 0;
        while (r->pos < r->len && r->s[r->pos] >= '0' &&
               r->s[r->pos] <= '9') {
            r->pos++;
            frac++;
        }
        if (frac == 0)
            return false;
    }
    if (r->pos < r->len && (r->s[r->pos] == 'e' || r->s[r->pos] == 'E')) {
        r->pos++;
        if (r->pos < r->len &&
            (r->s[r->pos] == '+' || r->s[r->pos] == '-'))
            r->pos++;
        size_t exp = 0;
        while (r->pos < r->len && r->s[r->pos] >= '0' &&
               r->s[r->pos] <= '9') {
            r->pos++;
            exp++;
        }
        if (exp == 0)
            return false;
    }
    return r->pos > start;
}

static bool json_skip_value(struct json_reader *r, int depth)
{
    if (depth > 16)
        return false;
    json_ws(r);
    if (r->pos >= r->len)
        return false;
    char c = r->s[r->pos];
    if (c == '"')
        return json_string(r, NULL, 0);
    if (c == '{') {
        r->pos++;
        json_ws(r);
        if (r->pos < r->len && r->s[r->pos] == '}') {
            r->pos++;
            return true;
        }
        for (;;) {
            if (!json_string(r, NULL, 0))
                return false;
            json_ws(r);
            if (r->pos >= r->len || r->s[r->pos] != ':')
                return false;
            r->pos++;
            if (!json_skip_value(r, depth + 1))
                return false;
            json_ws(r);
            if (r->pos >= r->len)
                return false;
            if (r->s[r->pos] == ',') {
                r->pos++;
                json_ws(r);
                continue;
            }
            if (r->s[r->pos] == '}') {
                r->pos++;
                return true;
            }
            return false;
        }
    }
    if (c == '[') {
        r->pos++;
        json_ws(r);
        if (r->pos < r->len && r->s[r->pos] == ']') {
            r->pos++;
            return true;
        }
        for (;;) {
            if (!json_skip_value(r, depth + 1))
                return false;
            json_ws(r);
            if (r->pos >= r->len)
                return false;
            if (r->s[r->pos] == ',') {
                r->pos++;
                json_ws(r);
                continue;
            }
            if (r->s[r->pos] == ']') {
                r->pos++;
                return true;
            }
            return false;
        }
    }
    if (r->len - r->pos >= 4 && strncmp(r->s + r->pos, "true", 4) == 0) {
        r->pos += 4;
        return true;
    }
    if (r->len - r->pos >= 5 && strncmp(r->s + r->pos, "false", 5) == 0) {
        r->pos += 5;
        return true;
    }
    if (r->len - r->pos >= 4 && strncmp(r->s + r->pos, "null", 4) == 0) {
        r->pos += 4;
        return true;
    }
    return json_skip_number(r);
}

static bool json_parse_deps(struct json_reader *r, struct pkg_descriptor *d)
{
    json_ws(r);
    if (r->pos >= r->len || r->s[r->pos] != '[')
        return false;
    r->pos++;
    json_ws(r);
    if (r->pos < r->len && r->s[r->pos] == ']') {
        r->pos++;
        return true;
    }
    for (;;) {
        if (d->dep_count >= PKGMAN_MAX_DEPS)
            return false;
        if (!json_string(r, d->deps[d->dep_count],
                         sizeof(d->deps[d->dep_count])))
            return false;
        d->dep_count++;
        json_ws(r);
        if (r->pos >= r->len)
            return false;
        if (r->s[r->pos] == ',') {
            r->pos++;
            json_ws(r);
            continue;
        }
        if (r->s[r->pos] == ']') {
            r->pos++;
            return true;
        }
        return false;
    }
}

static bool json_parse_descriptor(const char *data, size_t len,
                                  struct pkg_descriptor *d)
{
    memset(d, 0, sizeof(*d));
    struct json_reader r = { data, len, 0 };
    json_ws(&r);
    if (r.pos >= r.len || r.s[r.pos] != '{')
        return false;
    r.pos++;
    json_ws(&r);
    if (r.pos < r.len && r.s[r.pos] == '}') {
        r.pos++;
        json_ws(&r);
        return r.pos == r.len;
    }

    for (;;) {
        char key[32];
        if (!json_string(&r, key, sizeof(key)))
            return false;
        json_ws(&r);
        if (r.pos >= r.len || r.s[r.pos] != ':')
            return false;
        r.pos++;
        json_ws(&r);

        if (strcmp(key, "name") == 0) {
            if (!json_string(&r, d->name, sizeof(d->name)))
                return false;
        } else if (strcmp(key, "version") == 0) {
            if (!json_string(&r, d->version, sizeof(d->version)))
                return false;
        } else if (strcmp(key, "author") == 0) {
            if (!json_string(&r, d->author, sizeof(d->author)))
                return false;
        } else if (strcmp(key, "description") == 0) {
            if (!json_string(&r, d->description, sizeof(d->description)))
                return false;
        } else if (strcmp(key, "download-url") == 0) {
            if (!json_string(&r, d->url, sizeof(d->url)))
                return false;
        } else if (strcmp(key, "checksum") == 0) {
            if (!json_string(&r, d->checksum, sizeof(d->checksum)))
                return false;
        } else if (strcmp(key, "deps") == 0) {
            if (!json_parse_deps(&r, d))
                return false;
        } else {
            if (!json_skip_value(&r, 0))
                return false;
        }

        json_ws(&r);
        if (r.pos >= r.len)
            return false;
        if (r.s[r.pos] == ',') {
            r.pos++;
            json_ws(&r);
            continue;
        }
        if (r.s[r.pos] == '}') {
            r.pos++;
            break;
        }
        return false;
    }
    json_ws(&r);
    if (r.pos != r.len)
        return false;
    d->has_checksum = d->checksum[0] != '\0';
    return true;
}

/* ------------------------------------------------------------------------- */
/* Install / remove / list                                                   */

static int pm_install_bytes(const uint8_t *data, size_t len,
                            const char *display_path)
{
    struct zip_archive z;
    const char *zip_error = zip_parse(data, len, &z);
    if (zip_error) {
        kprintf("Error: Failed to extract %s: %s\n", display_path, zip_error);
        return -1;
    }

    char root[PKGMAN_PATH_MAX];
    root[0] = '\0';
    if (!zip_find_root(&z, root, sizeof(root))) {
        /* No keg-name.txt subdirectory was found; install from archive root. */
        root[0] = '\0';
    }
    size_t root_len = strlen(root);

    char name[PKGMAN_NAME_MAX];
    char marker_path[PKGMAN_PATH_MAX];
    if (!pm_copy(marker_path, sizeof(marker_path), root) ||
        strlen(marker_path) + sizeof("keg-name.txt") >= sizeof(marker_path)) {
        kprintf("Error: Failed to extract %s: package path too long\n",
                display_path);
        zip_free(&z);
        return -1;
    }
    strcpy(marker_path + root_len, "keg-name.txt");

    const struct zip_entry *marker_entry = NULL;
    for (size_t i = 0; i < z.count; i++) {
        if (strcmp(z.entries[i].name, marker_path) == 0) {
            marker_entry = &z.entries[i];
            break;
        }
    }

    if (marker_entry) {
        const uint8_t *marker_data = NULL;
        size_t marker_len = 0;
        const char *reason = NULL;
        if (!zip_entry_data(&z, marker_entry, &marker_data, &marker_len,
                            &reason)) {
            kprintf("Error: Failed to extract %s: %s\n", display_path, reason);
            zip_free(&z);
            return -1;
        }
        if (!pm_extract_keg_name(marker_data, marker_len,
                                 name, sizeof(name))) {
            kprintf("Error: Invalid package name in %s "
                    "(must contain only lowercase letters, digits, dot, "
                    "underscore, hyphen)\n", display_path);
            zip_free(&z);
            return -1;
        }
    } else {
        const char *base = pm_basename(display_path);
        if (!pm_copy(name, sizeof(name), base)) {
            kprintf("Error: Invalid package name in %s\n", display_path);
            zip_free(&z);
            return -1;
        }
        char *dot = strrchr(name, '.');
        if (dot && (strcmp(dot, ".keg") == 0 || strcmp(dot, ".aro") == 0))
            *dot = '\0';
        if (!pm_valid_pkg_name(name)) {
            kprintf("Error: Invalid package name: '%s' "
                    "(must contain only lowercase letters, digits, dot, "
                    "underscore, hyphen)\n", name);
            zip_free(&z);
            return -1;
        }
    }

    struct pkg_entry *pkg = kcalloc(1, sizeof(*pkg));
    if (!pkg) {
        kprintf("Error: Out of memory installing %s\n", display_path);
        zip_free(&z);
        return -1;
    }
    pm_copy(pkg->name, sizeof(pkg->name), name);

    if (!pm_build_manifest(pkg, &z, root, display_path)) {
        pm_free_entry(pkg);
        zip_free(&z);
        return -1;
    }
    zip_free(&z);

    pkg->tracked = true;
    if (strcmp(name, "pkgman") == 0 || strcmp(name, "auro") == 0) {
        kprintf("Not tracking %s in the installed list "
                "(it is the package manager)\n", name);
        pkg->tracked = false;
    }

    struct pkg_entry *old = pm_unlink_package(name);
    if (old)
        pm_free_entry(old);
    if (pkg->tracked)
        g_installed_count++;
    pkg->next = g_installed;
    g_installed = pkg;
    return 0;
}

static int pm_install_file(const char *path)
{
    if (!pm_ends_with(path, ".keg") && !pm_ends_with(path, ".aro"))
        kprintf("Warning: File does not have .keg or .aro extension: %s\n", path);

    void *data = NULL;
    size_t size = 0;
    if (fs_read_file(path, &data, &size) != 0) {
        kprintf("Error: File not found: %s\n", path);
        return -1;
    }
    kprintf("Installing %s...\n", path);
    int rc = pm_install_bytes((const uint8_t *)data, size, path);
    kfree(data);
    if (rc == 0)
        kprintf("Successfully installed %s\n", path);
    return rc;
}

static int cmd_install(int argc, char **argv)
{
    if (argc == 0) {
        kprintf("Error: No package file specified\n");
        kprintf("Usage: %s install <file.keg|.aro...>\n", PKGMAN_PROGRAM_NAME);
        return 1;
    }
    int failed = 0;
    for (int i = 0; i < argc; i++) {
        if (pm_install_file(argv[i]) != 0)
            failed = 1;
    }
    return failed;
}

static int cmd_remove(int argc, char **argv)
{
    if (argc == 0) {
        kprintf("Error: No package specified\n");
        kprintf("Usage: %s remove <package...>\n", PKGMAN_PROGRAM_NAME);
        return 1;
    }
    int failed = 0;
    for (int i = 0; i < argc; i++) {
        const char *input = argv[i];
        char name[PKGMAN_NAME_MAX];
        if (!pm_lower_copy(name, sizeof(name), input)) {
            kprintf("Error: Package '%s' is not installed\n", input);
            failed = 1;
            continue;
        }
        struct pkg_entry *pkg = pm_find_package(name);
        if (!pkg || !pkg->tracked) {
            kprintf("Error: Package '%s' is not installed\n", input);
            failed = 1;
            continue;
        }
        kprintf("Removing %s...\n", input);
        struct pkg_entry *removed = pm_unlink_package(name);
        if (removed)
            pm_free_entry(removed);
        kprintf("Successfully removed %s\n", input);
    }
    return failed;
}

static int cmd_list(void)
{
    if (g_installed_count == 0) {
        kprintf("No packages installed\n");
        return 0;
    }
    kprintf("Installed packages:\n");
    for (struct pkg_entry *p = g_installed; p; p = p->next) {
        if (p->tracked)
            kprintf("  %s\n", p->name);
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Repository configuration and network-dependent commands                   */

static void pm_strip_trailing_slashes(char *url)
{
    size_t len = strlen(url);
    size_t scheme_end = 0;
    if (strncmp(url, "http://", 7) == 0)
        scheme_end = 7;
    else if (strncmp(url, "https://", 8) == 0)
        scheme_end = 8;
    while (len > scheme_end && url[len - 1] == '/')
        url[--len] = '\0';
}

static int cmd_add_repo(int argc, char **argv)
{
    if (argc != 2) {
        kprintf("Error: Invalid arguments\n");
        kprintf("Usage: %s add-repo <name> <url>\n", PKGMAN_PROGRAM_NAME);
        return 1;
    }
    const char *name = argv[0];
    const char *url = argv[1];
    if (!pm_valid_repo_name(name)) {
        kprintf("Error: Invalid repository name: %s\n", name);
        return 1;
    }
    if (strcmp(name, PKGMAN_DEFAULT_REPO_NAME) == 0) {
        kprintf("Error: Repository name '%s' is reserved\n",
                PKGMAN_DEFAULT_REPO_NAME);
        return 1;
    }
    if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) {
        kprintf("Error: Repository URL must start with http:// or https://\n");
        return 1;
    }

    char clean[PKGMAN_REPO_URL_MAX];
    if (!pm_copy(clean, sizeof(clean), url)) {
        kprintf("Error: Repository URL is too long\n");
        return 1;
    }
    pm_strip_trailing_slashes(clean);
    if (clean[0] == '\0' ||
        (strncmp(clean, "http://", 7) == 0 && strlen(clean) <= 7) ||
        (strncmp(clean, "https://", 8) == 0 && strlen(clean) <= 8)) {
        kprintf("Error: Repository URL is empty\n");
        return 1;
    }

    for (size_t i = 0; i < g_repo_count; i++) {
        if (strcmp(g_repos[i].name, name) == 0) {
            kprintf("Error: Repository '%s' already exists\n", name);
            return 1;
        }
    }
    if (g_repo_count >= PKGMAN_MAX_REPOS) {
        kprintf("Error: Repository list is full\n");
        return 1;
    }
    pm_copy(g_repos[g_repo_count].name,
            sizeof(g_repos[g_repo_count].name), name);
    pm_copy(g_repos[g_repo_count].url,
            sizeof(g_repos[g_repo_count].url), clean);
    g_repo_count++;
    kprintf("Added repository '%s'\n", name);
    return 0;
}

static int cmd_remove_repo(int argc, char **argv)
{
    if (argc != 1) {
        kprintf("Error: Invalid arguments\n");
        kprintf("Usage: %s remove-repo <name>\n", PKGMAN_PROGRAM_NAME);
        return 1;
    }
    const char *name = argv[0];
    if (strcmp(name, PKGMAN_DEFAULT_REPO_NAME) == 0) {
        kprintf("Error: The default repository cannot be removed\n");
        return 1;
    }
    for (size_t i = 0; i < g_repo_count; i++) {
        if (strcmp(g_repos[i].name, name) == 0) {
            for (size_t j = i + 1; j < g_repo_count; j++)
                g_repos[j - 1] = g_repos[j];
            g_repo_count--;
            kprintf("Removed repository '%s'\n", name);
            return 0;
        }
    }
    kprintf("Error: Repository '%s' not found\n", name);
    return 1;
}

static void pm_report_repo_fetch_failures(void)
{
    kprintf("Warning: Failed to fetch package index from %s "
            "(networking is not available on UCS yet)\n",
            PKGMAN_DEFAULT_REPO_NAME);
    for (size_t i = 0; i < g_repo_count; i++) {
        kprintf("Warning: Failed to fetch package index from %s "
                "(networking is not available on UCS yet)\n",
                g_repos[i].name);
    }
}

static int cmd_repo(int argc, char **argv)
{
    if (argc == 0) {
        kprintf("Error: No package specified\n");
        kprintf("Usage: %s repo <package...>\n", PKGMAN_PROGRAM_NAME);
        return 1;
    }
    kprintf("Fetching package indexes...\n");
    pm_report_repo_fetch_failures();
    int missing = 0;
    for (int i = 0; i < argc; i++) {
        kprintf("Error: Package '%s' not found in repository\n", argv[i]);
        missing = 1;
    }
    return missing;
}

static int cmd_get(int argc, char **argv)
{
    if (argc == 0) {
        kprintf("Error: No packages specified\n");
        kprintf("Usage: %s get <url...>\n", PKGMAN_PROGRAM_NAME);
        return 1;
    }
    int failed = 0;
    for (int i = 0; i < argc; i++) {
        kprintf("Downloading %s...\n", argv[i]);
        kprintf("Error: Failed to download %s "
                "(networking is not available on UCS yet)\n", argv[i]);
        failed = 1;
    }
    return failed;
}

static int cmd_update(int argc, char **argv)
{
    (void)argv;
    if (argc != 0) {
        kprintf("Error: Invalid arguments\n");
        kprintf("Usage: %s update\n", PKGMAN_PROGRAM_NAME);
        return 1;
    }
    kprintf("Checking for pkgman updates...\n");
    kprintf("Error: Failed to fetch update information from %s/pkgman.update "
            "(networking is not available on UCS yet)\n",
            PKGMAN_DEFAULT_REPO_URL);
    return 1;
}

static int cmd_fixperms(int argc, char **argv)
{
    (void)argv;
    if (argc != 0) {
        kprintf("Error: Invalid arguments\n");
        kprintf("Usage: %s fixperms\n", PKGMAN_PROGRAM_NAME);
        return 1;
    }
    kprintf("pkgman: installed files are virtual on UCS; no permissions to fix\n");
    return 0;
}

/* ------------------------------------------------------------------------- */
/* .ikeg/.iaro descriptor loading                                            */

static int pm_read_confirm_line(char *buf, size_t cap)
{
    size_t len = 0;
    for (;;) {
        int c = console_getchar();
        if (c == 0x03) {
            console_puts("^C\n");
            buf[0] = '\0';
            return -1;
        }
        if (c == '\r' || c == '\n') {
            console_putc('\n');
            buf[len] = '\0';
            return (int)len;
        }
        if (c == '\b' || c == 0x7F) {
            if (len > 0) {
                len--;
                console_puts("\b \b");
            }
            continue;
        }
        if (c >= 0x20 && c < 0x7F && len + 1 < cap) {
            buf[len++] = (char)c;
            console_putc((char)c);
        }
    }
}

static int pm_confirm_install(const char *name)
{
    for (;;) {
        kprintf("  Install %s? [y/N]: ", name);
        char answer[16];
        int n = pm_read_confirm_line(answer, sizeof(answer));
        if (n < 0) {
            kprintf("Skipping %s\n", name);
            return 0;
        }
        if (n == 0 || (answer[0] == 'n' && answer[1] == '\0') ||
            (answer[0] == 'N' && answer[1] == '\0')) {
            kprintf("Skipping %s\n", name);
            return 0;
        }
        if ((answer[0] == 'y' && answer[1] == '\0') ||
            (answer[0] == 'Y' && answer[1] == '\0'))
            return 1;
        kprintf("  Please answer y or n.\n");
    }
}

static bool pm_has_dependency(const char *name)
{
    struct pkg_entry *pkg = pm_find_package(name);
    return pkg != NULL && pkg->tracked;
}

static int pm_handle_dependencies(const struct pkg_descriptor *d)
{
    size_t missing = 0;
    for (size_t i = 0; i < d->dep_count; i++) {
        if (!pm_valid_pkg_name(d->deps[i])) {
            kprintf("Error: Invalid dependency name '%s'\n", d->deps[i]);
            return -1;
        }
        if (!pm_has_dependency(d->deps[i]))
            missing++;
    }
    if (missing == 0)
        return 0;

    kprintf("Installing %u dependency(ies)...\n", (unsigned)missing);
    for (size_t i = 0; i < d->dep_count; i++) {
        if (pm_has_dependency(d->deps[i]))
            continue;
        kprintf("Fetching package indexes...\n");
        pm_report_repo_fetch_failures();
        kprintf("Error: Package '%s' not found in repository\n", d->deps[i]);
        kprintf("Error: Failed to install dependency '%s'\n", d->deps[i]);
        return -1;
    }
    return 0;
}

static int pm_load_descriptor_file(const char *path)
{
    void *raw = NULL;
    size_t raw_size = 0;
    if (fs_read_file(path, &raw, &raw_size) != 0) {
        kprintf("Error: File not found: %s\n", path);
        return 1;
    }
    if (!pm_ends_with(path, ".ikeg") && !pm_ends_with(path, ".iaro"))
        kprintf("Warning: File does not have .ikeg or .iaro extension: %s\n",
                path);

    kprintf("Reading %s...\n", path);
    struct pkg_descriptor desc;
    if (!json_parse_descriptor((const char *)raw, raw_size, &desc)) {
        kprintf("Error: Failed to parse JSON from %s\n", path);
        kfree(raw);
        return 1;
    }
    kfree(raw);

    if (!desc.name[0]) {
        kprintf("Error: Missing 'name' field in %s\n", path);
        return 1;
    }
    if (!pm_valid_pkg_name(desc.name)) {
        kprintf("Error: Invalid package name: '%s'\n", desc.name);
        return 1;
    }
    if (!desc.url[0]) {
        kprintf("Error: Missing 'download-url' field in %s\n", path);
        return 1;
    }
    if (!desc.has_checksum && !g_insecure) {
        kprintf("Error: Package '%s' has no checksum. "
                "Use --insecure to install unsigned packages.\n", desc.name);
        return 1;
    }
    if (!desc.has_checksum && g_insecure)
        kprintf("Warning: Package '%s' has no checksum; "
                "continuing because --insecure was specified\n", desc.name);

    if (pm_handle_dependencies(&desc) != 0)
        return 1;

    kprintf("\n");
    kprintf("  Package:        %s\n", desc.name);
    if (desc.version[0])
        kprintf("  Version:        %s\n", desc.version);
    if (desc.author[0])
        kprintf("  Author:         %s\n", desc.author);
    if (desc.description[0])
        kprintf("  Description:    %s\n", desc.description);
    kprintf("  Download URL:   %s\n", desc.url);
    kprintf("\n");

    if (!pm_confirm_install(desc.name))
        return 0;

    kprintf("Downloading %s...\n", desc.url);
    void *pkg_data = NULL;
    size_t pkg_size = 0;
    bool remote = (strncmp(desc.url, "http://", 7) == 0 ||
                   strncmp(desc.url, "https://", 8) == 0);
    if (remote) {
        kprintf("Error: Failed to download %s "
                "(networking is not available on UCS yet)\n", desc.url);
        return 1;
    }
    if (fs_read_file(desc.url, &pkg_data, &pkg_size) != 0) {
        kprintf("Error: Failed to download %s\n", desc.url);
        return 1;
    }
    const char *filename = pm_basename(desc.url);
    kprintf("Successfully downloaded %s\n", filename);

    if (desc.has_checksum && !g_insecure) {
        char computed[65];
        sha256_hex((const uint8_t *)pkg_data, pkg_size, computed);
        if (!pm_eq_ci(computed, desc.checksum)) {
            kprintf("Error: Checksum mismatch for %s: expected %s, got %s\n",
                    desc.name, desc.checksum, computed);
            kfree(pkg_data);
            return 1;
        }
        kprintf("Checksum verified: %s\n", computed);
    }

    kprintf("Installing %s...\n", desc.url);
    int rc = pm_install_bytes((const uint8_t *)pkg_data, pkg_size, desc.url);
    kfree(pkg_data);
    if (rc != 0)
        return 1;
    kprintf("Successfully installed %s\n", desc.url);
    return 0;
}

static int cmd_load(int argc, char **argv)
{
    if (argc == 0) {
        kprintf("Error: No .ikeg file specified\n");
        kprintf("Usage: %s load <file.ikeg|.iaro...>\n", PKGMAN_PROGRAM_NAME);
        return 1;
    }
    int failed = 0;
    for (int i = 0; i < argc; i++) {
        if (pm_load_descriptor_file(argv[i]) != 0)
            failed = 1;
    }
    return failed;
}

/* ------------------------------------------------------------------------- */
/* Help and main dispatcher                                                  */

static void cmd_help(void)
{
    kprintf("%s v%s\n", PKGMAN_PROGRAM_NAME, PKGMAN_VERSION);
    kprintf("Auro-compatible package manager for UCS\n");
    kprintf("\n");
    kprintf("Usage: %s [--insecure|-I] <command> [options] [packages...]\n",
            PKGMAN_PROGRAM_NAME);
    kprintf("\n");
    kprintf("Commands:\n");
    kprintf("  install <file.keg|.aro...>  Install .keg or .aro packages\n");
    kprintf("  remove <package...>         Remove installed packages\n");
    kprintf("  get <url...>                Download and install from URL\n");
    kprintf("  load <file.ikeg|.iaro...>   Install from an .ikeg or .iaro descriptor\n");
    kprintf("  repo <package...>           Install from configured repositories\n");
    kprintf("  add-repo <name> <url>       Add a repository (session config)\n");
    kprintf("  remove-repo <name>          Remove a repository\n");
    kprintf("  fixperms                    Fix permissions on the pkg store\n");
    kprintf("  update                      Update pkgman from the default repository\n");
    kprintf("  list                        List installed packages\n");
    kprintf("  help                        Show this help message\n");
    kprintf("  --version                   Show version information\n");
    kprintf("\n");
    kprintf("Examples:\n");
    kprintf("  %s install /demo.keg\n", PKGMAN_PROGRAM_NAME);
    kprintf("  %s load /demo.ikeg\n", PKGMAN_PROGRAM_NAME);
    kprintf("\n");
    kprintf("Global options:\n");
    kprintf("  --insecure, -I  Disable checksum verification\n");
    kprintf("\n");
    kprintf("Notes:\n");
    kprintf("  .keg/.aro archives must use uncompressed (ZIP_STORED) entries.\n");
    kprintf("  Installed manifests live in memory until UCS has a writable FS.\n");
    kprintf("  Network commands will work once the TODO networking driver lands.\n");
}

static void cmd_version(void)
{
    kprintf("%s version %s\n", PKGMAN_PROGRAM_NAME, PKGMAN_VERSION);
}

int pkgman_main(int argc, char **argv)
{
    g_insecure = false;
    int i = 0;
    while (i < argc && argv[i][0] == '-' && argv[i][1] != '\0') {
        if (strcmp(argv[i], "--insecure") == 0 || strcmp(argv[i], "-I") == 0) {
            g_insecure = true;
            i++;
        } else if (strcmp(argv[i], "--help") == 0 ||
                   strcmp(argv[i], "-h") == 0) {
            cmd_help();
            return 0;
        } else if (strcmp(argv[i], "--version") == 0 ||
                   strcmp(argv[i], "-v") == 0) {
            cmd_version();
            return 0;
        } else {
            kprintf("Error: Unknown flag: %s\n", argv[i]);
            kprintf("Run '%s help' for usage information\n", PKGMAN_PROGRAM_NAME);
            return 1;
        }
    }

    if (i >= argc) {
        cmd_help();
        return 0;
    }

    const char *command = argv[i++];
    int sub_argc = argc - i;
    char **sub_argv = argv + i;

    if (strcmp(command, "install") == 0)
        return cmd_install(sub_argc, sub_argv);
    if (strcmp(command, "remove") == 0)
        return cmd_remove(sub_argc, sub_argv);
    if (strcmp(command, "get") == 0)
        return cmd_get(sub_argc, sub_argv);
    if (strcmp(command, "load") == 0)
        return cmd_load(sub_argc, sub_argv);
    if (strcmp(command, "repo") == 0)
        return cmd_repo(sub_argc, sub_argv);
    if (strcmp(command, "add-repo") == 0)
        return cmd_add_repo(sub_argc, sub_argv);
    if (strcmp(command, "remove-repo") == 0)
        return cmd_remove_repo(sub_argc, sub_argv);
    if (strcmp(command, "update") == 0)
        return cmd_update(sub_argc, sub_argv);
    if (strcmp(command, "list") == 0)
        return cmd_list();
    if (strcmp(command, "fixperms") == 0)
        return cmd_fixperms(sub_argc, sub_argv);
    if (strcmp(command, "help") == 0) {
        cmd_help();
        return 0;
    }
    if (strcmp(command, "version") == 0) {
        cmd_version();
        return 0;
    }

    kprintf("Error: Unknown command: %s\n", command);
    kprintf("Run '%s help' for usage information\n", PKGMAN_PROGRAM_NAME);
    return 1;
}
