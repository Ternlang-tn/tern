// qio: the few system calls ternq needs that Tern's std doesn't have (append-only
// files with fdatasync, CRC-32, signals). All of the broker's logic is in the .tn files.
#include <stdint.h>
#include <stdbool.h>
int64_t qio_open_append(const char *path);
int64_t qio_nofile(void);
int64_t qio_write(int64_t fd, const char *data, int64_t n);
void qio_close(int64_t fd);
int64_t qio_sync(int64_t fd, int64_t full);
int64_t qio_truncate(const char *path, int64_t len);
int64_t qio_fsync_dir(const char *path);
int64_t qio_crc32(const char *data, int64_t n);
int64_t qio_crc32_at(const char *data, int64_t off, int64_t n);
void qio_crc32_many(const char *data, const int64_t *lens, int64_t n, int64_t *crcs);
int64_t qio_signals(void);
int64_t qio_rss_kb(void);
int64_t qio_now_us(void);
int64_t qio_rename(const char *src, const char *dst);
void qio_wake_signals(int64_t fd);
void qio_shutdown(int64_t fd);
void qio_flush(void);
