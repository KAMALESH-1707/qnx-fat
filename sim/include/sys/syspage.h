#ifndef FAT_SIM_SYSPAGE_H
#define FAT_SIM_SYSPAGE_H
#include <stdint.h>
struct fat_sim_qtime { uint64_t cycles_per_sec; };
struct fat_sim_syspage { int num_cpu; };
extern struct fat_sim_qtime fat_sim_qtime;
extern struct fat_sim_syspage *_syspage_ptr;
#define SYSPAGE_ENTRY(e) (&fat_sim_##e)
#endif
