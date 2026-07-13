#pragma once
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

bool Music_Visualizer_IsRunning(void);
void Music_Visualizer_Start(void);
void Music_Visualizer_Stop(void);
void Music_Visualizer_SetColor(uint8_t r, uint8_t g, uint8_t b);

#ifdef __cplusplus
}
#endif
