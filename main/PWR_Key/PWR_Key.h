#pragma once
#include "driver/gpio.h"
#include "Display_SPD2010.h"

#define PWR_KEY_Input_PIN   6
#define PWR_Control_PIN     7
 
#define Device_Restart_Time_MS   3000
#define Device_Shutdown_Time_MS  6000

void Fall_Asleep(void);
void Shutdown(void);
void Restart(void);

void PWR_Init(void);
void PWR_Loop(void);
