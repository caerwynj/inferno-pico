/* includes from libpico */
#ifdef up
#undef up
#define _RESTORE_UP_MACRO 1
#endif

#include "pico_stdlib.h"
#include "irq.h"
#include "clocks.h"
#include "hardware_regs/intctrl.h"
#include "sync.h"
#include "timer.h"
#include "pico_time.h"
#include "unique_id.h"
#include "gpio.h"
#include "multicore.h"

#undef offsetof
#undef assert

#ifdef _RESTORE_UP_MACRO
#undef _RESTORE_UP_MACRO
#define up (curmach()->externup)
#endif
