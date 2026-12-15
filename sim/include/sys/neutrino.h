#ifndef FAT_SIM_NEUTRINO_H
#define FAT_SIM_NEUTRINO_H
#include <stdint.h>
#include <signal.h>
#include <time.h>
uint64_t ClockCycles(void);
int ClockTime(int id, const uint64_t *nw, uint64_t *old);
int TraceEvent(int cmd, ...);
int ChannelCreate(unsigned flags);
int ConnectAttach(uint32_t nd, pid_t pid, int chid, unsigned index, int flags);
#define _NTO_SIDE_CHANNEL        0x40000000
#define _PULSE_CODE_MINAVAIL     0
#define SIGEV_PULSE_PRIO_INHERIT (-1)
#define FAT_SIM_SIGEV_PULSE      0x5051
struct _pulse { uint16_t type, subtype; int8_t code; uint8_t zero[3]; union sigval value; int32_t scoid; };
int MsgReceivePulse(int chid, void *pulse, size_t bytes, void *info);
#define SIGEV_PULSE_INIT(ev, coid, prio, code, val) do { \
    (ev)->sigev_notify = FAT_SIM_SIGEV_PULSE; (ev)->sigev_signo = (coid); \
    (ev)->sigev_value.sival_int = (code); (void)(prio); (void)(val); } while (0)
int fat_sim_timer_create(clockid_t c, struct sigevent *ev, timer_t *t);
int fat_sim_timer_settime(timer_t t, int flags, const struct itimerspec *v, struct itimerspec *o);
int fat_sim_timer_getoverrun(timer_t t);
#define timer_create     fat_sim_timer_create
#define timer_settime    fat_sim_timer_settime
#define timer_getoverrun fat_sim_timer_getoverrun
#endif
