#pragma once

#include <stdint.h>
#include <string.h>
#include "esp_log.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define I2C_SCL_IO                  10        
#define I2C_SDA_IO                  11         
#define I2C_MASTER_NUM              0        
#define I2C_MASTER_FREQ_HZ          400000    
#define I2C_MASTER_TIMEOUT_MS       1000

extern i2c_master_bus_handle_t i2c_bus_handle;

void I2C_Init(void);

i2c_master_dev_handle_t i2c_get_device_handle(uint8_t dev_addr);

esp_err_t I2C_Write(uint8_t Driver_addr, uint8_t Reg_addr, const uint8_t *Reg_data, uint32_t Length);
esp_err_t I2C_Read(uint8_t Driver_addr, uint8_t Reg_addr, uint8_t *Reg_data, uint32_t Length);
