#ifndef FAT_SIM_IOFUNC_H
#define FAT_SIM_IOFUNC_H
#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>
#include <sys/stat.h>
#ifndef IOFUNC_OCB_T
#define IOFUNC_OCB_T struct _iofunc_ocb
#endif
typedef struct _sim_ctx {
    struct { pid_t pid; } info;
    void *rptr; size_t rlen;         /* reply set by _RESMGR_PTR */
    void *priv;
} resmgr_context_t;
typedef union {
    struct { uint16_t type, combine_len; int32_t dcmd; int32_t nbytes; int32_t zero; } i;
    struct { int32_t zero; int32_t ret_val; int32_t nbytes; int32_t zero2; } o;
} io_devctl_t;
struct _iofunc_mount;
typedef struct _iofunc_attr { mode_t mode; struct _iofunc_mount *mount; } iofunc_attr_t;
typedef struct _iofunc_ocb { iofunc_attr_t *attr; int ioflag; } iofunc_ocb_t;
typedef struct _iofunc_funcs {
    unsigned nfuncs;
    IOFUNC_OCB_T *(*ocb_calloc)(resmgr_context_t *, iofunc_attr_t *);
    void (*ocb_free)(IOFUNC_OCB_T *);
} iofunc_funcs_t;
typedef struct _iofunc_mount { unsigned flags, conf; dev_t dev; int blocksize; iofunc_funcs_t *funcs; } iofunc_mount_t;
typedef struct { unsigned nfuncs; } resmgr_connect_funcs_t;
typedef struct {
    unsigned nfuncs;
    int (*devctl)(resmgr_context_t *, io_devctl_t *, IOFUNC_OCB_T *);
    int (*close_ocb)(resmgr_context_t *, void *, IOFUNC_OCB_T *);
} resmgr_io_funcs_t;
#define _DEVCTL_DATA(m)         ((void *)((char *)&(m) + sizeof(m)))
#define _RESMGR_DEFAULT         (-0x7001)
#define FAT_SIM_REPLY           (-0x7002)
#define _RESMGR_PTR(c, p, n)    fat_sim_reply((c), (p), (n))
#define _RESMGR_CONNECT_NFUNCS  1
#define _RESMGR_IO_NFUNCS       2
#define _IOFUNC_NFUNCS          2
#define _FTYPE_ANY              0
int  fat_sim_reply(resmgr_context_t *ctp, void *p, size_t n);
void iofunc_func_init(unsigned nc, resmgr_connect_funcs_t *c, unsigned ni, resmgr_io_funcs_t *io);
void iofunc_attr_init(iofunc_attr_t *a, mode_t mode, iofunc_attr_t *dattr, void *info);
int  iofunc_devctl_default(resmgr_context_t *, io_devctl_t *, iofunc_ocb_t *);
int  iofunc_close_ocb_default(resmgr_context_t *, void *, iofunc_ocb_t *);
#endif
