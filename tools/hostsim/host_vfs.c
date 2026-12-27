/*
 * host_vfs.c - the hard disk of the emulated machine, kept in memory.
 *
 * The image file given on the command line is read once and never written: the guest's disk is an
 * anonymous memory file (memfd) that starts as a copy of it. Every run therefore starts from the same
 * disk contents, whatever a previous run wrote, and several runs can use the same image at the same time.
 *
 * The core opens disk images by path (port/dosio.c: fopen, stat, fstat) and detects their format by the
 * file name extension. It gets the virtual name "/hostsim/hdd0.<ext>"; the program is linked with
 * --wrap=fopen64 --wrap=stat64 --wrap=fstat64 and the wrappers below map that name to the memory file.
 * All other paths go to the C library unchanged. The time stamps of the memory file are reported as a
 * constant, because the core stores the time stamp of every disk image in its save states.
 */
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "hostsim.h"

#if !defined(_FILE_OFFSET_BITS) || _FILE_OFFSET_BITS != 64
#error "hostsim is built with -D_FILE_OFFSET_BITS=64 (the wrappers below are the 64-bit variants)"
#endif

#define VDISK_PREFIX "/hostsim/hdd0"
#define VDISK_MTIME  789004800 /* 1995-01-01 12:00:00 UTC */

static int      s_fd = -1;
static char     s_fdpath[32];
static char     s_vpath[64];
static dev_t    s_dev;
static ino_t    s_ino;
static uint8_t* s_pristine;
static size_t   s_size;

FILE* __real_fopen64(const char* path, const char* mode);
int   __real_stat64(const char* path, struct stat* st);
int   __real_fstat64(int fd, struct stat* st);

static const char* map_path(const char* path) {
    if (s_fd >= 0 && path != NULL && strcmp(path, s_vpath) == 0) return s_fdpath;
    return path;
}

static void fix_times(struct stat* st) {
    if (s_fd >= 0 && st->st_dev == s_dev && st->st_ino == s_ino) {
        st->st_atim.tv_sec  = st->st_mtim.tv_sec = st->st_ctim.tv_sec = VDISK_MTIME;
        st->st_atim.tv_nsec = st->st_mtim.tv_nsec = st->st_ctim.tv_nsec = 0;
    }
}

FILE* __wrap_fopen64(const char* path, const char* mode) {
    return __real_fopen64(map_path(path), mode);
}

int __wrap_stat64(const char* path, struct stat* st) {
    int ret = __real_stat64(map_path(path), st);
    if (ret == 0) fix_times(st);
    return ret;
}

int __wrap_fstat64(int fd, struct stat* st) {
    int ret = __real_fstat64(fd, st);
    if (ret == 0) fix_times(st);
    return ret;
}

const char* hostvfs_disk_load(const char* host_path) {
    int in = open(host_path, O_RDONLY | O_CLOEXEC);
    if (in < 0) {
        fprintf(stderr, "hostsim: cannot open %s: %s\n", host_path, strerror(errno));
        return NULL;
    }
    struct stat st;
    if (__real_fstat64(in, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > (off_t)0x7fffffff) {
        fprintf(stderr, "hostsim: %s is not a usable disk image file\n", host_path);
        close(in);
        return NULL;
    }
    s_size     = (size_t)st.st_size;
    s_pristine = calloc(1, s_size);
    size_t got = 0;
    while (s_pristine && got < s_size) {
        ssize_t n = read(in, s_pristine + got, s_size - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(in);
    if (!s_pristine || got != s_size) {
        fprintf(stderr, "hostsim: reading %s failed\n", host_path);
        return NULL;
    }

    s_fd = memfd_create("hostsim-hdd0", MFD_CLOEXEC);
    if (s_fd < 0) {
        fprintf(stderr, "hostsim: memfd_create: %s\n", strerror(errno));
        return NULL;
    }
    if (!hostvfs_disk_write(0, s_pristine, s_size) || __real_fstat64(s_fd, &st) != 0) {
        fprintf(stderr, "hostsim: cannot create the in-memory disk: %s\n", strerror(errno));
        return NULL;
    }
    s_dev = st.st_dev;
    s_ino = st.st_ino;
    snprintf(s_fdpath, sizeof(s_fdpath), "/proc/self/fd/%d", s_fd);

    /* the virtual name keeps the extension: the core selects the image format (HDI, NHD, THD, VHD...) by it */
    const char* base = strrchr(host_path, '/');
    base             = base ? base + 1 : host_path;
    const char* ext  = strrchr(base, '.');
    if (ext == NULL || strlen(ext) > 8) ext = "";
    snprintf(s_vpath, sizeof(s_vpath), VDISK_PREFIX "%s", ext);
    return s_vpath;
}

size_t hostvfs_disk_size(void) {
    return s_size;
}

const uint8_t* hostvfs_disk_pristine(void) {
    return s_pristine;
}

bool hostvfs_disk_read(uint64_t offset, void* buf, size_t len) {
    uint8_t* p = buf;
    while (len) {
        ssize_t n = pread(s_fd, p, len, (off_t)offset);
        if (n <= 0) return false;
        p      += n;
        offset += (uint64_t)n;
        len    -= (size_t)n;
    }
    return true;
}

bool hostvfs_disk_write(uint64_t offset, const void* buf, size_t len) {
    const uint8_t* p = buf;
    while (len) {
        ssize_t n = pwrite(s_fd, p, len, (off_t)offset);
        if (n <= 0) return false;
        p      += n;
        offset += (uint64_t)n;
        len    -= (size_t)n;
    }
    return true;
}
