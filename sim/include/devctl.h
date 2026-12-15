/* QNX-FAT Linux emulation harness: NOT QNX. Lets the target sources build and
 * run on Linux so the logic can be tested without a QNX target. */
#ifndef FAT_SIM_DEVCTL_H
#define FAT_SIM_DEVCTL_H
#include <stddef.h>
#include <stdint.h>
#define _DCMD_MISC   0x05
#define DEVDIR_NONE  0x00000000
#define DEVDIR_TO    0x80000000
#define DEVDIR_FROM  0x40000000
#define __DIOT(c, n, t) ((int)((sizeof(t) << 16) + ((c) << 8) + (n) + DEVDIR_TO))
#define __DIOF(c, n, t) ((int)((sizeof(t) << 16) + ((c) << 8) + (n) + DEVDIR_FROM))
int devctl(int fd, int dcmd, void *data, size_t nbytes, int *info);
int fat_sim_open(const char *path, int flags, ...);
#define open fat_sim_open   /* paths under /dev/fat go to a unix socket */
#endif
