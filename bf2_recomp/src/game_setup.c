/*
 * First-launch setup: find the extracted Xbox disc files, or ask for them.
 *
 * The player supplies the files from their own disc. They can link a folder
 * that already holds the extracted disc, or pick a disc image (.iso / .xiso),
 * which is unpacked once into game_files beside the executable. Either way the
 * result is written to bf2_recomp.ini ([Game] game_dir / game_iso), so later
 * launches go straight to the game. Run with -setup to choose again.
 *
 * The image is unpacked rather than read in place because every file the
 * guest opens goes through the host file system (kernel_file.c on both
 * hosts); unpacking keeps that path, and the mod loader, unchanged.
 *
 * The XDVDFS reader follows tools/xboxrecomp/tools/xiso/xdvdfs.py: probe the
 * known partition bases for the volume magic and walk directory sectors
 * linearly instead of following the tree links.
 */
#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif

#include "game_setup.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef COBJMACROS
#    define COBJMACROS
#  endif
#  include <windows.h>
#  include <objbase.h>
#  include <shobjidl.h>
#  include <shlobj.h>
#  include <commctrl.h>
#  ifdef _MSC_VER
/* Common Controls 6, for TaskDialogIndirect's command-link buttons. Without
 * it the choice falls back to a Yes/No/Cancel message box. */
#    pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")
#  endif
#  define GS_SEP '\\'
#  define gs_strcasecmp _stricmp
#else
#  include <SDL.h>
#  include <errno.h>
#  include <fcntl.h>
#  include <signal.h>
#  include <spawn.h>
#  include <strings.h>
#  include <sys/stat.h>
#  include <sys/statvfs.h>
#  include <sys/types.h>
#  include <sys/wait.h>
#  include <unistd.h>
#  define GS_SEP '/'
#  define gs_strcasecmp strcasecmp
extern char **environ;
#endif

#define GS_PATH 1024
#define GS_TITLE "Star Wars: Battlefront II Recomp"

enum { CHOICE_QUIT = 0, CHOICE_ISO = 1, CHOICE_DIR = 2 };

/* ── Small host helpers ───────────────────────────────────── */

static int env_on(const char *name)
{
    const char *v = getenv(name);
    return v && *v && *v != '0';
}

#ifdef _WIN32
static int widen(const char *s, WCHAR *out, int n)
{
    return MultiByteToWideChar(CP_UTF8, 0, s, -1, out, n) > 0;
}

static int narrow(const WCHAR *s, char *out, int n)
{
    return WideCharToMultiByte(CP_UTF8, 0, s, -1, out, n, NULL, NULL) > 0;
}
#endif

FILE *game_setup_fopen(const char *path, const char *mode)
{
#ifdef _WIN32
    WCHAR wpath[GS_PATH], wmode[16];
    if (!widen(path, wpath, GS_PATH) || !widen(mode, wmode, 16))
        return NULL;
    return _wfopen(wpath, wmode);
#else
    return fopen(path, mode);
#endif
}

static int is_dir(const char *path)
{
#ifdef _WIN32
    WCHAR w[GS_PATH];
    DWORD a;
    if (!widen(path, w, GS_PATH))
        return 0;
    a = GetFileAttributesW(w);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

static int is_file(const char *path)
{
#ifdef _WIN32
    WCHAR w[GS_PATH];
    DWORD a;
    if (!widen(path, w, GS_PATH))
        return 0;
    a = GetFileAttributesW(w);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
#endif
}

int game_setup_mkdir(const char *path)
{
#ifdef _WIN32
    WCHAR w[GS_PATH];
    if (widen(path, w, GS_PATH))
        CreateDirectoryW(w, NULL);
#else
    mkdir(path, 0755);
#endif
    return is_dir(path);
}

static int is_sep(char c)
{
#ifdef _WIN32
    return c == '\\' || c == '/';
#else
    return c == '/';
#endif
}

static int mkdir_p(const char *path)
{
    char buf[GS_PATH];
    size_t i;
    if (snprintf(buf, sizeof buf, "%s", path) >= (int)sizeof buf)
        return 0;
    for (i = 1; buf[i]; i++) {
        if (is_sep(buf[i]) && !is_sep(buf[i - 1]) && buf[i - 1] != ':') {
            char c = buf[i];
            buf[i] = '\0';
            game_setup_mkdir(buf);
            buf[i] = c;
        }
    }
    return game_setup_mkdir(buf);
}

static int join(char *out, size_t n, const char *a, const char *b)
{
    size_t len = strlen(a);
    int w = (len && is_sep(a[len - 1]))
          ? snprintf(out, n, "%s%s", a, b)
          : snprintf(out, n, "%s%c%s", a, GS_SEP, b);
    return w > 0 && (size_t)w < n;
}

static int has_xbe(const char *dir)
{
    char p[GS_PATH];
    return join(p, sizeof p, dir, "default.xbe") && is_file(p);
}

static void exe_dir(char *out, size_t n)
{
    char *slash;
#ifdef _WIN32
    WCHAR w[GS_PATH];
    DWORD len = GetModuleFileNameW(NULL, w, GS_PATH);
    if (len == 0 || len >= GS_PATH || !narrow(w, out, (int)n)) {
        snprintf(out, n, ".");
        return;
    }
    slash = strrchr(out, '\\');
#else
    ssize_t len = readlink("/proc/self/exe", out, n - 1);
    if (len <= 0) {
        snprintf(out, n, ".");
        return;
    }
    out[len] = '\0';
    slash = strrchr(out, '/');
#endif
    if (slash)
        *slash = '\0';
    else
        snprintf(out, n, ".");
}

static uint64_t free_space(const char *dir)
{
#ifdef _WIN32
    WCHAR w[GS_PATH];
    ULARGE_INTEGER avail;
    if (widen(dir, w, GS_PATH) && GetDiskFreeSpaceExW(w, &avail, NULL, NULL))
        return avail.QuadPart;
#else
    struct statvfs sv;
    if (statvfs(dir, &sv) == 0)
        return (uint64_t)sv.f_bavail * sv.f_frsize;
#endif
    return UINT64_MAX;
}

static int seek64(FILE *f, uint64_t off)
{
#ifdef _WIN32
    return _fseeki64(f, (__int64)off, SEEK_SET) == 0;
#else
    return fseeko(f, (off_t)off, SEEK_SET) == 0;
#endif
}

static uint64_t file_size(FILE *f)
{
#ifdef _WIN32
    if (_fseeki64(f, 0, SEEK_END) != 0)
        return 0;
    return (uint64_t)_ftelli64(f);
#else
    if (fseeko(f, 0, SEEK_END) != 0)
        return 0;
    return (uint64_t)ftello(f);
#endif
}

/* ── XDVDFS reader ────────────────────────────────────────── */

#define XISO_SECTOR 2048u
#define XISO_ATTR_DIR 0x10
static const char XISO_MAGIC[20] = { 'M','I','C','R','O','S','O','F','T','*',
                                     'X','B','O','X','*','M','E','D','I','A' };

typedef struct {
    FILE *f;
    uint64_t base, size;
    uint32_t root_sector, root_size;
} Xiso;

typedef struct {
    char name[256];
    uint32_t sector, size;
    uint8_t attr;
} XisoEntry;

typedef int (*ProgressFn)(void *ctx, uint64_t done, uint64_t total, const char *name);

typedef struct {
    Xiso *x;
    uint64_t total, done;
    ProgressFn progress;
    void *ctx;
    unsigned char *buf;
    char *err;
    size_t errn;
    int cancelled;
} XisoJob;

static uint32_t rd32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint16_t rd16(const unsigned char *p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

static int xiso_open(Xiso *x, const char *path, char *err, size_t errn)
{
    static const uint64_t bases[] = { 0x00000000, 0x0000FD90, 0x00030600, 0x0FD90000, 0x18300000 };
    unsigned char desc[0x1C];
    size_t i;

    memset(x, 0, sizeof *x);
    x->f = game_setup_fopen(path, "rb");
    if (!x->f) {
        snprintf(err, errn, "The file could not be opened:\n%s", path);
        return 0;
    }
    x->size = file_size(x->f);
    for (i = 0; i < sizeof bases / sizeof bases[0]; i++) {
        uint64_t off = bases[i] + 32 * XISO_SECTOR;
        if (off + XISO_SECTOR > x->size || !seek64(x->f, off) ||
            fread(desc, 1, sizeof desc, x->f) != sizeof desc)
            continue;
        if (!memcmp(desc, XISO_MAGIC, sizeof XISO_MAGIC)) {
            x->base = bases[i];
            x->root_sector = rd32(desc + 0x14);
            x->root_size = rd32(desc + 0x18);
            return 1;
        }
    }
    snprintf(err, errn, "This is not an Xbox disc image (no XDVDFS volume found):\n%s", path);
    fclose(x->f);
    x->f = NULL;
    return 0;
}

static int xiso_extent_ok(const Xiso *x, uint32_t sector, uint64_t size)
{
    uint64_t off = x->base + (uint64_t)sector * XISO_SECTOR;
    return off <= x->size && size <= x->size - off;
}

static int xiso_list(XisoJob *j, uint32_t sector, uint32_t size, XisoEntry **out, size_t *count)
{
    unsigned char *data;
    XisoEntry *list = NULL;
    size_t n = 0, cap = 0;
    uint32_t blk;

    *out = NULL;
    *count = 0;
    if (size == 0)
        return 1;
    if (size > 16u * 1024 * 1024 || !xiso_extent_ok(j->x, sector, size)) {
        snprintf(j->err, j->errn, "The disc image is damaged (bad directory extent).");
        return 0;
    }
    data = (unsigned char *)malloc(size);
    if (!data || !seek64(j->x->f, j->x->base + (uint64_t)sector * XISO_SECTOR) ||
        fread(data, 1, size, j->x->f) != size) {
        free(data);
        snprintf(j->err, j->errn, "Reading the disc image failed.");
        return 0;
    }

    /* Entries are packed per sector; 0xFFFF links or a zero-length name end a
     * sector's run. */
    for (blk = 0; blk < size; blk += XISO_SECTOR) {
        uint32_t len = size - blk < XISO_SECTOR ? size - blk : XISO_SECTOR;
        uint32_t off = 0;
        while (off + 14 <= len) {
            const unsigned char *p = data + blk + off;
            unsigned nlen = p[13], k;
            int ascii = 1;
            if ((rd16(p) == 0xFFFF && rd16(p + 2) == 0xFFFF) || nlen == 0 || off + 14 + nlen > len)
                break;
            for (k = 0; k < nlen; k++)
                if (p[14 + k] < 0x20 || p[14 + k] >= 0x7F)
                    ascii = 0;
            if (!ascii)
                break;
            if (n == cap) {
                XisoEntry *grown;
                cap = cap ? cap * 2 : 32;
                grown = (XisoEntry *)realloc(list, cap * sizeof *list);
                if (!grown) {
                    free(list);
                    free(data);
                    snprintf(j->err, j->errn, "Out of memory reading the disc image.");
                    return 0;
                }
                list = grown;
            }
            memcpy(list[n].name, p + 14, nlen);
            list[n].name[nlen] = '\0';
            list[n].sector = rd32(p + 4);
            list[n].size = rd32(p + 8);
            list[n].attr = p[12];
            n++;
            off += (14 + nlen + 3) & ~3u;
        }
    }
    free(data);
    *out = list;
    *count = n;
    return 1;
}

static int safe_name(const char *s)
{
    if (!*s || !strcmp(s, ".") || !strcmp(s, ".."))
        return 0;
    return strpbrk(s, "/\\:*?\"<>|") == NULL;
}

static int xiso_copy_file(XisoJob *j, const XisoEntry *e, const char *dest)
{
    uint64_t left = e->size;
    FILE *out;

    if (!xiso_extent_ok(j->x, e->sector, e->size) ||
        !seek64(j->x->f, j->x->base + (uint64_t)e->sector * XISO_SECTOR)) {
        snprintf(j->err, j->errn, "The disc image is damaged or incomplete (%s).", e->name);
        return 0;
    }
    out = game_setup_fopen(dest, "wb");
    if (!out) {
        snprintf(j->err, j->errn, "Could not create:\n%s", dest);
        return 0;
    }
    while (left > 0) {
        size_t chunk = left < (1u << 20) ? (size_t)left : (1u << 20);
        if (fread(j->buf, 1, chunk, j->x->f) != chunk) {
            fclose(out);
            snprintf(j->err, j->errn, "Reading the disc image failed (%s).", e->name);
            return 0;
        }
        if (fwrite(j->buf, 1, chunk, out) != chunk) {
            fclose(out);
            snprintf(j->err, j->errn, "Writing failed (is the disk full?):\n%s", dest);
            return 0;
        }
        left -= chunk;
        j->done += chunk;
        if (j->progress && j->progress(j->ctx, j->done, j->total, e->name)) {
            fclose(out);
            j->cancelled = 1;
            return 0;
        }
    }
    if (fclose(out) != 0) {
        snprintf(j->err, j->errn, "Writing failed (is the disk full?):\n%s", dest);
        return 0;
    }
    return 1;
}

/* Counts sizes when dest is NULL, otherwise extracts. The root default.xbe is
 * skipped here and written last, so an interrupted unpack never looks like a
 * finished one to has_xbe(). */
static int xiso_walk(XisoJob *j, uint32_t sector, uint32_t size, const char *dest, int depth)
{
    XisoEntry *list;
    size_t count, i;
    int ok = 1;

    if (depth > 32) {
        snprintf(j->err, j->errn, "The disc image is damaged (directories nest too deep).");
        return 0;
    }
    if (!xiso_list(j, sector, size, &list, &count))
        return 0;
    for (i = 0; ok && i < count; i++) {
        const XisoEntry *e = &list[i];
        char path[GS_PATH];
        if (!safe_name(e->name)) {
            snprintf(j->err, j->errn, "The disc image contains an invalid file name.");
            ok = 0;
            break;
        }
        if (dest && !join(path, sizeof path, dest, e->name)) {
            snprintf(j->err, j->errn, "The destination path is too long.");
            ok = 0;
            break;
        }
        if (e->attr & XISO_ATTR_DIR) {
            if (dest && !game_setup_mkdir(path)) {
                snprintf(j->err, j->errn, "Could not create folder:\n%s", path);
                ok = 0;
            } else {
                ok = xiso_walk(j, e->sector, e->size, dest ? path : NULL, depth + 1);
            }
        } else if (!dest) {
            j->total += e->size;
        } else if (!(depth == 0 && !gs_strcasecmp(e->name, "default.xbe"))) {
            ok = xiso_copy_file(j, e, path);
        }
    }
    free(list);
    return ok;
}

/* 1 = unpacked, 0 = failed (err set), -1 = cancelled. */
static int xiso_extract_all(const char *iso, const char *dest, ProgressFn progress, void *ctx,
                            char *err, size_t errn)
{
    Xiso x;
    XisoJob j;
    XisoEntry *root;
    size_t count, i;
    const XisoEntry *xbe = NULL;
    char xbe_path[GS_PATH];
    int ok;

    if (!xiso_open(&x, iso, err, errn))
        return 0;
    memset(&j, 0, sizeof j);
    j.x = &x;
    j.progress = progress;
    j.ctx = ctx;
    j.err = err;
    j.errn = errn;

    if (!xiso_list(&j, x.root_sector, x.root_size, &root, &count)) {
        fclose(x.f);
        return 0;
    }
    for (i = 0; i < count; i++)
        if (!(root[i].attr & XISO_ATTR_DIR) && !gs_strcasecmp(root[i].name, "default.xbe"))
            xbe = &root[i];
    if (!xbe) {
        snprintf(err, errn, "This disc image has no default.xbe, so it is not a game disc:\n%s", iso);
        free(root);
        fclose(x.f);
        return 0;
    }

    ok = xiso_walk(&j, x.root_sector, x.root_size, NULL, 0);
    if (ok && !mkdir_p(dest)) {
        snprintf(err, errn, "Could not create folder:\n%s", dest);
        ok = 0;
    }
    if (ok) {
        uint64_t avail = free_space(dest);
        if (avail != UINT64_MAX && avail < j.total) {
            snprintf(err, errn, "Not enough free space in\n%s\n\nUnpacking needs %.1f GB; %.1f GB is free.",
                     dest, j.total / 1e9, avail / 1e9);
            ok = 0;
        }
    }
    j.buf = ok ? (unsigned char *)malloc(1u << 20) : NULL;
    if (ok && !j.buf) {
        snprintf(err, errn, "Out of memory.");
        ok = 0;
    }
    if (ok)
        ok = xiso_walk(&j, x.root_sector, x.root_size, dest, 0);
    if (ok)
        ok = join(xbe_path, sizeof xbe_path, dest, "default.xbe") && xiso_copy_file(&j, xbe, xbe_path);

    free(j.buf);
    free(root);
    fclose(x.f);
    if (j.cancelled)
        return -1;
    return ok;
}

/* ── Messages, choice dialog, file picker ─────────────────── */

static const char INTRO[] =
    "Star Wars: Battlefront II Recomp runs the game from the files on your own\n"
    "original Xbox disc. Point it at them once and the choice is remembered\n"
    "in bf2_recomp.ini (start with -setup to change it later).\n\n"
    "Disc image: pick a .iso / .xiso of the disc. Its files are unpacked once\n"
    "into a game_files folder beside the game (about 4 GB).\n\n"
    "Extracted folder: pick a folder that already holds default.xbe and the\n"
    "rest of the disc. Nothing is copied.";

static void show_message(int error, const char *text)
{
    fprintf(stderr, "[SETUP] %s\n", text);
    if (env_on("RECOMP_HEADLESS"))
        return;
#ifdef _WIN32
    {
        WCHAR w[4096];
        if (widen(text, w, 4096))
            MessageBoxW(NULL, w, L"" GS_TITLE, error ? MB_ICONERROR : MB_ICONINFORMATION);
    }
#else
    SDL_ShowSimpleMessageBox(error ? SDL_MESSAGEBOX_ERROR : SDL_MESSAGEBOX_INFORMATION,
                             GS_TITLE, text, NULL);
#endif
}

#ifndef _WIN32
static int have_display(void)
{
    const char *x = getenv("DISPLAY"), *w = getenv("WAYLAND_DISPLAY");
    return (x && *x) || (w && *w);
}

static int tty_read_line(const char *prompt, char *out, size_t n)
{
    size_t len;
    if (!isatty(STDIN_FILENO))
        return 0;
    fprintf(stderr, "%s", prompt);
    if (!fgets(out, (int)n, stdin))
        return 0;
    len = strcspn(out, "\r\n");
    out[len] = '\0';
    /* Drag-and-drop into a terminal quotes paths. */
    if (len >= 2 && (out[0] == '\'' || out[0] == '"') && out[len - 1] == out[0]) {
        memmove(out, out + 1, len - 2);
        out[len - 2] = '\0';
    }
    return out[0] != '\0';
}

/* Run a helper and capture its stdout. Returns its exit status, or 127 when
 * it is not installed. */
static int run_capture(char *const argv[], char *out, size_t n)
{
    posix_spawn_file_actions_t fa;
    int p[2], status = 127;
    pid_t pid;
    size_t got = 0;

    out[0] = '\0';
    if (pipe2(p, O_CLOEXEC) != 0)
        return 127;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, p[1], STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    if (posix_spawnp(&pid, argv[0], &fa, NULL, argv, environ) != 0) {
        posix_spawn_file_actions_destroy(&fa);
        close(p[0]);
        close(p[1]);
        return 127;
    }
    posix_spawn_file_actions_destroy(&fa);
    close(p[1]);
    for (;;) {
        ssize_t r;
        if (got + 1 >= n) {
            char sink[256];
            r = read(p[0], sink, sizeof sink);
        } else {
            r = read(p[0], out + got, n - 1 - got);
            if (r > 0)
                got += (size_t)r;
        }
        if (r == 0 || (r < 0 && errno != EINTR))
            break;
    }
    close(p[0]);
    out[got] = '\0';
    out[strcspn(out, "\r\n")] = '\0';
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

/* 1 = picked, 0 = cancelled, -1 = no picker installed. */
static int pick_path(int folder, char *out, size_t n)
{
    const char *home = getenv("HOME");
    const char *desk = getenv("XDG_CURRENT_DESKTOP");
    const char *start = home && *home ? home : "/";
    char kstart[GS_PATH];
    const char *title = folder ? "Select the folder that contains default.xbe"
                               : "Select your Battlefront II Xbox disc image";
    char *zen_file[] = { "zenity", "--file-selection", "--title", (char *)title,
                         "--file-filter=Xbox disc image (*.iso, *.xiso) | *.iso *.ISO *.xiso *.XISO",
                         "--file-filter=All files | *", NULL };
    char *zen_dir[] = { "zenity", "--file-selection", "--directory", "--title", (char *)title, NULL };
    char *kde_file[] = { "kdialog", "--title", (char *)title, "--getopenfilename", kstart,
                         "*.iso *.ISO *.xiso *.XISO|Xbox disc image (*.iso, *.xiso)", NULL };
    char *kde_dir[] = { "kdialog", "--title", (char *)title, "--getexistingdirectory", kstart, NULL };
    char **order[4];
    int prefer_kde = desk && (strstr(desk, "KDE") || strstr(desk, "kde"));
    int i, k = 0;

    if (!have_display())
        return -1;
    snprintf(kstart, sizeof kstart, "%s", start);
    if (prefer_kde)
        order[k++] = folder ? kde_dir : kde_file;
    order[k++] = folder ? zen_dir : zen_file;
    if (!prefer_kde)
        order[k++] = folder ? kde_dir : kde_file;
    order[k] = NULL;

    for (i = 0; order[i]; i++) {
        int rc;
        /* qarma is a drop-in zenity replacement on some Qt desktops. */
        rc = run_capture(order[i], out, n);
        if (rc == 127 && !strcmp(order[i][0], "zenity")) {
            order[i][0] = "qarma";
            rc = run_capture(order[i], out, n);
            order[i][0] = "zenity";
        }
        if (rc == 127)
            continue;
        return rc == 0 && out[0] ? 1 : 0;
    }
    return -1;
}
#else
/* 1 = picked, 0 = cancelled, -1 = no picker available. */
static int pick_path(int folder, char *out, size_t n)
{
    IFileOpenDialog *dlg = NULL;
    IShellItem *item = NULL;
    FILEOPENDIALOGOPTIONS opts = 0;
    PWSTR picked = NULL;
    HRESULT hr;
    int result = 0;

    hr = CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER,
                          &IID_IFileOpenDialog, (void **)&dlg);
    if (FAILED(hr))
        return -1;
    IFileOpenDialog_GetOptions(dlg, &opts);
    opts |= FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | (folder ? FOS_PICKFOLDERS : FOS_FILEMUSTEXIST);
    IFileOpenDialog_SetOptions(dlg, opts);
    if (folder) {
        IFileOpenDialog_SetTitle(dlg, L"Select the folder that contains default.xbe");
    } else {
        static const COMDLG_FILTERSPEC types[] = {
            { L"Xbox disc image (*.iso, *.xiso)", L"*.iso;*.xiso" },
            { L"All files (*.*)", L"*.*" },
        };
        IFileOpenDialog_SetTitle(dlg, L"Select your Battlefront II Xbox disc image");
        IFileOpenDialog_SetFileTypes(dlg, 2, types);
    }
    hr = IFileOpenDialog_Show(dlg, NULL);
    if (SUCCEEDED(hr) && SUCCEEDED(IFileOpenDialog_GetResult(dlg, &item))) {
        if (SUCCEEDED(IShellItem_GetDisplayName(item, SIGDN_FILESYSPATH, &picked))) {
            result = narrow(picked, out, (int)n);
            CoTaskMemFree(picked);
        }
        IShellItem_Release(item);
    }
    IFileOpenDialog_Release(dlg);
    return result;
}
#endif

static int ask_choice(const char *note)
{
    char text[4096];
    snprintf(text, sizeof text, "%s%s%s", note, *note ? "\n\n" : "", INTRO);
#ifdef _WIN32
    {
        typedef HRESULT (WINAPI *TaskDialogIndirectFn)(const TASKDIALOGCONFIG *, int *, int *, BOOL *);
        HMODULE cc = LoadLibraryW(L"comctl32.dll");
        TaskDialogIndirectFn td = cc ? (TaskDialogIndirectFn)(void *)GetProcAddress(cc, "TaskDialogIndirect") : NULL;
        WCHAR wnote[2048] = L"";
        WCHAR wtext[4096];
        int pressed = 0, r;

        if (td) {
            static const TASKDIALOG_BUTTON buttons[] = {
                { 101, L"Select a disc image (.iso)\n"
                       L"Unpacks the disc once into game_files beside the game (about 4 GB)." },
                { 102, L"Select an extracted folder\n"
                       L"Use a folder that already holds default.xbe and the disc files. Nothing is copied." },
            };
            TASKDIALOGCONFIG cfg;
            char content[2048];
            snprintf(content, sizeof content, "%s%s"
                     "Star Wars: Battlefront II Recomp runs the game from the files on your own "
                     "original Xbox disc. Point it at them once and the choice is remembered in "
                     "bf2_recomp.ini (start with -setup to change it later).",
                     note, *note ? "\n\n" : "");
            widen(content, wnote, 2048);
            memset(&cfg, 0, sizeof cfg);
            cfg.cbSize = sizeof cfg;
            cfg.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ALLOW_DIALOG_CANCELLATION;
            cfg.dwCommonButtons = TDCBF_CANCEL_BUTTON;
            cfg.pszWindowTitle = L"" GS_TITLE;
            cfg.pszMainIcon = *note ? TD_WARNING_ICON : TD_INFORMATION_ICON;
            cfg.pszMainInstruction = L"Link your Battlefront II Xbox disc";
            cfg.pszContent = wnote;
            cfg.cButtons = 2;
            cfg.pButtons = buttons;
            cfg.nDefaultButton = 101;
            if (SUCCEEDED(td(&cfg, &pressed, NULL, NULL)))
                return pressed == 101 ? CHOICE_ISO : pressed == 102 ? CHOICE_DIR : CHOICE_QUIT;
        }
        snprintf(text + strlen(text), sizeof text - strlen(text),
                 "\n\nYes: select a disc image\nNo: select an extracted folder\nCancel: quit");
        if (!widen(text, wtext, 4096))
            return CHOICE_QUIT;
        r = MessageBoxW(NULL, wtext, L"" GS_TITLE, MB_YESNOCANCEL | MB_ICONINFORMATION);
        return r == IDYES ? CHOICE_ISO : r == IDNO ? CHOICE_DIR : CHOICE_QUIT;
    }
#else
    if (have_display()) {
        const SDL_MessageBoxButtonData buttons[] = {
            { SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, CHOICE_ISO, "Disc image (.iso)..." },
            { 0, CHOICE_DIR, "Extracted folder..." },
            { SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, CHOICE_QUIT, "Quit" },
        };
        SDL_MessageBoxData data;
        int id = -1;
        memset(&data, 0, sizeof data);
        data.flags = *note ? SDL_MESSAGEBOX_WARNING : SDL_MESSAGEBOX_INFORMATION;
#if SDL_VERSION_ATLEAST(2, 0, 12)
        data.flags |= SDL_MESSAGEBOX_BUTTONS_LEFT_TO_RIGHT;
#endif
        data.title = GS_TITLE " - First launch";
        data.message = text;
        data.numbuttons = 3;
        data.buttons = buttons;
        if (SDL_ShowMessageBox(&data, &id) == 0)
            return id == CHOICE_ISO || id == CHOICE_DIR ? id : CHOICE_QUIT;
        fprintf(stderr, "[SETUP] message box unavailable: %s\n", SDL_GetError());
    }
    {
        char line[16];
        fprintf(stderr, "\n%s\n\n  1) Disc image (.iso)\n  2) Extracted folder\n  3) Quit\n", text);
        if (!tty_read_line("Choose [1-3]: ", line, sizeof line))
            return CHOICE_QUIT;
        return line[0] == '1' ? CHOICE_ISO : line[0] == '2' ? CHOICE_DIR : CHOICE_QUIT;
    }
#endif
}

/* ── Unpack progress ──────────────────────────────────────── */

#ifdef _WIN32
/* MSVC's shlobj_core.h declares IProgressDialog without IUnknown's 3 leading
 * slots in C mode and omits COBJMACROS wrappers, so use the exact COM ABI. */
typedef struct Bf2ProgressDialog Bf2ProgressDialog;
typedef struct Bf2ProgressDialogVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(Bf2ProgressDialog *, REFIID, void **);
    ULONG   (STDMETHODCALLTYPE *AddRef)(Bf2ProgressDialog *);
    ULONG   (STDMETHODCALLTYPE *Release)(Bf2ProgressDialog *);
    HRESULT (STDMETHODCALLTYPE *StartProgressDialog)(Bf2ProgressDialog *, HWND, IUnknown *, DWORD, LPCVOID);
    HRESULT (STDMETHODCALLTYPE *StopProgressDialog)(Bf2ProgressDialog *);
    HRESULT (STDMETHODCALLTYPE *SetTitle)(Bf2ProgressDialog *, PCWSTR);
    HRESULT (STDMETHODCALLTYPE *SetAnimation)(Bf2ProgressDialog *, HINSTANCE, UINT);
    BOOL    (STDMETHODCALLTYPE *HasUserCancelled)(Bf2ProgressDialog *);
    HRESULT (STDMETHODCALLTYPE *SetProgress)(Bf2ProgressDialog *, DWORD, DWORD);
    HRESULT (STDMETHODCALLTYPE *SetProgress64)(Bf2ProgressDialog *, ULONGLONG, ULONGLONG);
    HRESULT (STDMETHODCALLTYPE *SetLine)(Bf2ProgressDialog *, DWORD, PCWSTR, BOOL, LPCVOID);
    HRESULT (STDMETHODCALLTYPE *SetCancelMsg)(Bf2ProgressDialog *, PCWSTR, LPCVOID);
    HRESULT (STDMETHODCALLTYPE *Timer)(Bf2ProgressDialog *, DWORD, LPCVOID);
} Bf2ProgressDialogVtbl;
struct Bf2ProgressDialog {
    const Bf2ProgressDialogVtbl *lpVtbl;
};
#endif

typedef struct {
    int last_pct;
#ifdef _WIN32
    Bf2ProgressDialog *pd;
    DWORD last_tick;
#else
    pid_t pid;
    int fd;
#endif
} Progress;

static int progress_cb(void *ctx, uint64_t done, uint64_t total, const char *name)
{
    Progress *p = (Progress *)ctx;
    int pct = total ? (int)(done * 100 / total) : 100;
    int changed = pct != p->last_pct;

    if (changed) {
        fprintf(stderr, "\r[SETUP] Unpacking disc image: %3d%%%s", pct, pct >= 100 ? "\n" : "");
        p->last_pct = pct;
    }
#ifdef _WIN32
    if (p->pd) {
        DWORD now = GetTickCount();
        if (now - p->last_tick >= 100 || done == total) {
            WCHAR wname[300];
            if (widen(name, wname, 300))
                p->pd->lpVtbl->SetLine(p->pd, 2, wname, TRUE, NULL);
            p->pd->lpVtbl->SetProgress64(p->pd, done, total);
            p->last_tick = now;
        }
        if (p->pd->lpVtbl->HasUserCancelled(p->pd))
            return 1;
    }
#else
    if (p->fd >= 0 && changed) {
        char msg[400], safe[256];
        size_t i;
        int status = 0, wrote;
        pid_t exited;
        for (i = 0; name[i] && i + 1 < sizeof safe; i++)
            safe[i] = (name[i] == '<' || name[i] == '>' || name[i] == '&') ? '_' : name[i];
        safe[i] = '\0';
        snprintf(msg, sizeof msg, "%d\n# Unpacking %s (%d%%)\n", pct, safe, pct);
        wrote = write(p->fd, msg, strlen(msg)) >= 0;
        exited = waitpid(p->pid, &status, WNOHANG);
        if (!wrote || exited == p->pid) {
            close(p->fd);
            p->fd = -1;
            if (exited != p->pid)
                while (waitpid(p->pid, &status, 0) < 0 && errno == EINTR) {}
            p->pid = -1;
            /* 127: zenity is not installed; 0: it closed itself at 100%.
             * Anything else is the Cancel button. */
            if (WIFEXITED(status) && (WEXITSTATUS(status) == 127 || WEXITSTATUS(status) == 0))
                return 0;
            return 1;
        }
    }
#endif
    return 0;
}

static int unpack_with_progress(const char *iso, const char *dest, char *err, size_t errn)
{
    Progress p;
    int rc;
#ifndef _WIN32
    struct sigaction ign, old;
#endif

    memset(&p, 0, sizeof p);
    p.last_pct = -1;
    fprintf(stderr, "[SETUP] Unpacking %s\n[SETUP]   into %s\n", iso, dest);
#ifdef _WIN32
    if (SUCCEEDED(CoCreateInstance(&CLSID_ProgressDialog, NULL, CLSCTX_INPROC_SERVER,
                                   &IID_IProgressDialog, (void **)&p.pd))) {
        p.pd->lpVtbl->SetTitle(p.pd, L"" GS_TITLE);
        p.pd->lpVtbl->SetLine(p.pd, 1, L"Unpacking your disc image. This only happens once.", FALSE, NULL);
        p.pd->lpVtbl->SetCancelMsg(p.pd, L"Stopping...", NULL);
        p.pd->lpVtbl->StartProgressDialog(p.pd, NULL, NULL, PROGDLG_NORMAL | PROGDLG_AUTOTIME, NULL);
    } else {
        p.pd = NULL;
    }
    rc = xiso_extract_all(iso, dest, progress_cb, &p, err, errn);
    if (p.pd) {
        p.pd->lpVtbl->StopProgressDialog(p.pd);
        p.pd->lpVtbl->Release(p.pd);
    }
#else
    p.pid = -1;
    p.fd = -1;
    memset(&ign, 0, sizeof ign);
    ign.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &ign, &old);
    if (have_display() && !env_on("RECOMP_HEADLESS")) {
        posix_spawn_file_actions_t fa;
        int pp[2];
        char *argv[] = { "zenity", "--progress", "--title", GS_TITLE,
                         "--text", "Unpacking your disc image. This only happens once.",
                         "--percentage=0", "--auto-close", "--width=480", NULL };
        if (pipe2(pp, O_CLOEXEC) == 0) {
            posix_spawn_file_actions_init(&fa);
            posix_spawn_file_actions_adddup2(&fa, pp[0], STDIN_FILENO);
            posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
            posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
            if (posix_spawnp(&p.pid, argv[0], &fa, NULL, argv, environ) == 0) {
                p.fd = pp[1];
            } else {
                p.pid = -1;
                close(pp[1]);
            }
            posix_spawn_file_actions_destroy(&fa);
            close(pp[0]);
        }
    }
    rc = xiso_extract_all(iso, dest, progress_cb, &p, err, errn);
    if (p.fd >= 0)
        close(p.fd);
    if (p.pid > 0) {
        kill(p.pid, SIGTERM);
        while (waitpid(p.pid, NULL, 0) < 0 && errno == EINTR) {}
    }
    sigaction(SIGPIPE, &old, NULL);
#endif
    if (p.last_pct >= 0 && p.last_pct < 100)
        fprintf(stderr, "\n");
    return rc;
}

/* exe_dir/game_files, or a per-user folder when the game's own folder is
 * read-only (Program Files, a system package). */
static int default_unpack_dir(char *out, size_t n)
{
    char base[GS_PATH], probe[GS_PATH];
    FILE *f;

    exe_dir(base, sizeof base);
    if (join(out, n, base, "game_files") && mkdir_p(out) &&
        join(probe, sizeof probe, out, ".write_test") && (f = game_setup_fopen(probe, "wb")) != NULL) {
        fclose(f);
        remove(probe);
        return 1;
    }
#ifdef _WIN32
    {
        WCHAR w[MAX_PATH];
        if (FAILED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, w)) || !narrow(w, base, sizeof base))
            return 0;
        return join(out, n, base, "SWBF2Recomp\\game_files") && mkdir_p(out);
    }
#else
    {
        const char *xdg = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
        if (xdg && *xdg)
            snprintf(base, sizeof base, "%s", xdg);
        else if (home && *home)
            snprintf(base, sizeof base, "%s/.local/share", home);
        else
            return 0;
        return join(out, n, base, "swbf2_recomp/game_files") && mkdir_p(out);
    }
#endif
}

/* ── bf2_recomp.ini ───────────────────────────────────────── */

static void ini_path(char *out, size_t n)
{
    char dir[GS_PATH];
    exe_dir(dir, sizeof dir);
    if (join(out, n, dir, "bf2_recomp.ini") && is_file(out))
        return;
    if (is_file("bf2_recomp.ini")) {
        snprintf(out, n, "bf2_recomp.ini");
        return;
    }
    join(out, n, dir, "bf2_recomp.ini");
}

static int is_link_key(const char *line)
{
    const char *p = line;
    size_t len;
    while (*p == ' ' || *p == '\t')
        p++;
    len = strcspn(p, " \t=");
    if (p[len] != '=' && p[len] != ' ' && p[len] != '\t')
        return 0;
    return (len == 8 && (!strncmp(p, "game_dir", 8) || !strncmp(p, "game_iso", 8)));
}

static void write_link_keys(FILE *out, const char *game_dir, const char *iso)
{
    fprintf(out, "game_dir=%s\n", game_dir);
    if (iso && *iso)
        fprintf(out, "game_iso=%s\n", iso);
}

/* Replace [Game] game_dir / game_iso, keeping every other line. */
static int ini_save_link(const char *game_dir, const char *iso)
{
    char path[GS_PATH], tmp[GS_PATH + 8], line[4096];
    FILE *in, *out;
    int wrote = 0, in_game = 0, ok;

    ini_path(path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    out = game_setup_fopen(tmp, "w");
    if (!out)
        return 0;
    in = game_setup_fopen(path, "r");
    while (in && fgets(line, sizeof line, in)) {
        const char *p = line;
        while (*p == ' ' || *p == '\t')
            p++;
        if (is_link_key(line))
            continue;
        if (*p == '[') {
            if (in_game && !wrote) {
                write_link_keys(out, game_dir, iso);
                fputc('\n', out);
                wrote = 1;
            }
            in_game = !strncmp(p, "[Game]", 6);
        }
        fputs(line, out);
        if (line[0] && line[strlen(line) - 1] != '\n')
            fputc('\n', out);
    }
    if (in)
        fclose(in);
    if (in_game && !wrote) {
        write_link_keys(out, game_dir, iso);
        wrote = 1;
    }
    if (!wrote) {
        fprintf(out, "\n[Game]\n; Xbox disc files, linked on first launch. Start with -setup to choose again.\n");
        write_link_keys(out, game_dir, iso);
    }
    ok = fclose(out) == 0;
#ifdef _WIN32
    {
        WCHAR wtmp[GS_PATH], wpath[GS_PATH];
        ok = ok && widen(tmp, wtmp, GS_PATH) && widen(path, wpath, GS_PATH) &&
             MoveFileExW(wtmp, wpath, MOVEFILE_REPLACE_EXISTING);
    }
#else
    ok = ok && rename(tmp, path) == 0;
#endif
    if (!ok)
        remove(tmp);
    else
        fprintf(stderr, "[SETUP] Saved game_dir=%s to %s\n", game_dir, path);
    return ok;
}

/* ── Entry point ──────────────────────────────────────────── */

static int finish(char *out, size_t n, const char *dir, const char *iso, int save)
{
    if (save && !ini_save_link(dir, iso)) {
        char msg[GS_PATH * 2];
        char ini[GS_PATH];
        ini_path(ini, sizeof ini);
        snprintf(msg, sizeof msg, "Your game files are set up, but the choice could not be saved to\n%s\n\n"
                 "You will be asked again next launch.", ini);
        show_message(1, msg);
    }
    if (snprintf(out, n, "%s", dir) >= (int)n)
        return 0;
    return 1;
}

static int run_setup(char *out, size_t n, char *note, size_t note_n)
{
    int result = 0;
#ifdef _WIN32
    HRESULT co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
#endif

    for (;;) {
        char picked[GS_PATH], dest[GS_PATH], err[GS_PATH * 2];
        int choice = ask_choice(note), r;
        note[0] = '\0';
        if (choice == CHOICE_QUIT)
            break;

        r = pick_path(choice == CHOICE_DIR, picked, sizeof picked);
#ifndef _WIN32
        if (r < 0) {
            r = tty_read_line(choice == CHOICE_DIR ? "Path to the extracted disc folder: "
                                                   : "Path to the disc image: ",
                              picked, sizeof picked) ? 1 : -1;
        }
#endif
        if (r < 0) {
            show_message(1, "No system file picker is available"
#ifndef _WIN32
                            " (install zenity or kdialog)"
#endif
                            ".\n\nStart the game with --game-dir <folder> or --iso <disc image>,\n"
                            "or set game_dir in bf2_recomp.ini.");
            break;
        }
        if (r == 0)
            continue;

        if (choice == CHOICE_DIR) {
            if (!has_xbe(picked)) {
                snprintf(note, note_n, "That folder has no default.xbe:\n%s\n\n"
                         "Pick the folder you extracted the disc into, the one containing default.xbe.",
                         picked);
                continue;
            }
            result = finish(out, n, picked, NULL, 1);
            break;
        }

        if (!default_unpack_dir(dest, sizeof dest)) {
            snprintf(note, note_n, "Could not create a folder to unpack the disc into.");
            continue;
        }
        r = unpack_with_progress(picked, dest, err, sizeof err);
        if (r < 0) {
            snprintf(note, note_n, "Unpacking was cancelled.");
            continue;
        }
        if (r == 0) {
            snprintf(note, note_n, "The disc image could not be unpacked.\n%s", err);
            continue;
        }
        result = finish(out, n, dest, picked, 1);
        break;
    }

#ifdef _WIN32
    if (SUCCEEDED(co))
        CoUninitialize();
#endif
    return result;
}

int game_setup_locate(char *out, size_t n)
{
    static const char *const dirs[] = {
        ".", "game_files", "../game_files", "../../game_files", "../..", NULL
    };
    const char *linked = getenv("RECOMP_GAME_DIR");
    const char *iso = getenv("RECOMP_GAME_ISO");
    char note[GS_PATH * 3] = "", base[GS_PATH], cand[GS_PATH];
    int i;

    if (!env_on("RECOMP_SETUP")) {
        if (linked && *linked) {
            if (has_xbe(linked))
                return finish(out, n, linked, NULL, 0);
            snprintf(note, sizeof note, "The game folder linked earlier has no default.xbe:\n%s", linked);
        }
        for (i = 0; dirs[i]; i++) {
#ifdef _WIN32
            char d[64];
            size_t k;
            snprintf(d, sizeof d, "%s", dirs[i]);
            for (k = 0; d[k]; k++)
                if (d[k] == '/')
                    d[k] = '\\';
#else
            const char *d = dirs[i];
#endif
            if (has_xbe(d))
                return finish(out, n, d, NULL, 0);
        }
        exe_dir(base, sizeof base);
        if (has_xbe(base))
            return finish(out, n, base, NULL, 0);
        if (join(cand, sizeof cand, base, "game_files") && has_xbe(cand))
            return finish(out, n, cand, NULL, 0);

        /* A linked disc image whose unpacked copy is gone: unpack it again. */
        if (iso && *iso && is_file(iso)) {
            char err[GS_PATH * 2];
            int ok, r;
            if (linked && *linked)
                ok = snprintf(cand, sizeof cand, "%s", linked) < (int)sizeof cand;
            else
                ok = default_unpack_dir(cand, sizeof cand);
            r = ok ? unpack_with_progress(iso, cand, err, sizeof err) : 0;
            if (r == 1)
                return finish(out, n, cand, iso, 1);
            snprintf(note, sizeof note, "%s", r < 0 ? "Unpacking was cancelled."
                                                    : "The linked disc image could not be unpacked.");
            if (r == 0 && ok)
                snprintf(note + strlen(note), sizeof note - strlen(note), "\n%s", err);
        } else if (iso && *iso) {
            snprintf(note, sizeof note, "The disc image linked earlier is missing:\n%s", iso);
        }
    }

#ifndef _WIN32
    if (!have_display() && !isatty(STDIN_FILENO)) {
        fprintf(stderr, "[SETUP] %s%sNo game files found. Put the extracted disc in game_files/ beside the game,\n"
                        "        or start it with --game-dir <folder> or --iso <disc image>.\n",
                note, *note ? "\n" : "");
        return 0;
    }
#endif
    if (env_on("RECOMP_HEADLESS")) {
        fprintf(stderr, "[SETUP] %s%sNo game files found. Start with --game-dir <folder> or --iso <disc image>.\n",
                note, *note ? "\n" : "");
        return 0;
    }
    return run_setup(out, n, note, sizeof note);
}
