#pragma once

#include "pcf85063a.h"

void networkClockBegin(pcf85063a_dev_t *rtc);
void networkClockPoll();
void networkClockOpenSetup();
