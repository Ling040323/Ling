#include "I2C_Driver.h"

static const char *I2C_TAG = "I2C";

i2c_master_bus_handle_t i2c_bus_handle = NULL;

#define I2C_DEV_CACHE_SIZE  8

static struct {
    uint8_t addr;
    i2c_master_dev_handle_t handle;
} dev_cache[I2C_DEV_CACHE_SIZE];

i2c_master_dev_handle_t i2c_get_device_handle(uint8_t dev_addr)
{
    for (int i = 0; i < I2C_DEV_CACHE_SIZE; i++)
        if (dev_cache[i].addr == dev_addr && dev_cache[i].handle)
            return dev_cache[i].handle;

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = dev_addr,
        .scl_speed_hz    = I2C_MASTER_FREQ_HZ,
    };
    i2c_master_dev_handle_t dev = NULL;
    ESP_ERROR_CHECK(i2c_master_bus_add_device(i2c_bus_handle, &dev_cfg, &dev));

    for (int i = 0; i < I2C_DEV_CACHE_SIZE; i++) {
        if (!dev_cache[i].handle) {
            dev_cache[i].addr = dev_addr;
            dev_cache[i].handle = dev;
            return dev;
        }
    }
    return dev;
}

void I2C_Init(void)
{
    i2c_master_bus_config_t bus_cfg = {
        .clk_source        = I2C_CLK_SRC_DEFAULT,
        .i2c_port          = I2C_MASTER_NUM,
        .scl_io_num        = I2C_SCL_IO,
        .sda_io_num        = I2C_SDA_IO,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_cfg, &i2c_bus_handle));
    ESP_LOGI(I2C_TAG, "I2C initialized successfully");
}

esp_err_t I2C_Write(uint8_t Driver_addr, uint8_t Reg_addr,
                    const uint8_t *Reg_data, uint32_t Length)
{
    i2c_master_dev_handle_t dev = i2c_get_device_handle(Driver_addr);
    if (!dev) return ESP_FAIL;

    uint8_t buf[Length + 1];
    buf[0] = Reg_addr;
    if (Length) memcpy(&buf[1], Reg_data, Length);

    return i2c_master_transmit(dev, buf, Length + 1, I2C_MASTER_TIMEOUT_MS);
}

esp_err_t I2C_Read(uint8_t Driver_addr, uint8_t Reg_addr,
                   uint8_t *Reg_data, uint32_t Length)
{
    i2c_master_dev_handle_t dev = i2c_get_device_handle(Driver_addr);
    if (!dev) return ESP_FAIL;

    return i2c_master_transmit_receive(dev, &Reg_addr, 1,
                                       Reg_data, Length, I2C_MASTER_TIMEOUT_MS);
}
