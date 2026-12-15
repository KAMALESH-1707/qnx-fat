#ifndef FAT_SIM_DISPATCH_H
#define FAT_SIM_DISPATCH_H
#include <sys/iofunc.h>
typedef struct _sim_dispatch dispatch_t;
typedef resmgr_context_t dispatch_context_t;
typedef struct { int nparts_max; int msg_max_size; } resmgr_attr_t;
dispatch_t *dispatch_create(void);
int resmgr_attach(dispatch_t *, resmgr_attr_t *, const char *path, int ftype, unsigned flags,
                  resmgr_connect_funcs_t *, resmgr_io_funcs_t *, iofunc_attr_t *);
dispatch_context_t *dispatch_context_alloc(dispatch_t *);
dispatch_context_t *dispatch_block(dispatch_context_t *);
int dispatch_handler(dispatch_context_t *);
#endif
