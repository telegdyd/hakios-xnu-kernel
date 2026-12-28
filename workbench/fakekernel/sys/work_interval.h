#pragma once
#include "../fakekernel.h"
/* (XNU's bsd/sys/work_interval.h: whose work a frame's is) */
#define WORK_INTERVAL_TYPE_MASK (0xF0000000)
#define WORK_INTERVAL_TYPE_CA_RENDER_SERVER (0x2 << 28)
#define WORK_INTERVAL_TYPE_CA_CLIENT (0x3 << 28)
