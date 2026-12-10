#include "ina226.h"

#include <driver/i2c_master.h>
#include <esp_log.h>

#include <cstdint>

#define TAG "Ina226"

namespace {
constexpr uint8_t kRegConfig = 0x00;
constexpr uint8_t kRegShuntVoltage = 0x01;
constexpr uint8_t kRegBusVoltage = 0x02;
constexpr uint8_t kRegManufacturer = 0xFE;

// AVG=16, VBUSCT=1.1ms, VSHCT=1.1ms, 连续测分流+总线
constexpr uint16_t kConfigContinuous = 0x0527;
constexpr uint16_t kManufacturerTi = 0x5449;
constexpr int kTimeoutMs = 100;
}  // namespace

Ina226::Ina226(i2c_master_bus_handle_t bus, uint8_t address)
    : bus_(bus), address_(address) {}

Ina226::~Ina226() {
    if (dev_ != nullptr) {
        i2c_master_bus_rm_device(dev_);
        dev_ = nullptr;
    }
}

bool Ina226::Init() {
    if (bus_ == nullptr) {
        return false;
    }
    i2c_device_config_t cfg = {};
    cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    cfg.device_address = address_;
    cfg.scl_speed_hz = 100 * 1000;
    if (i2c_master_bus_add_device(bus_, &cfg, &dev_) != ESP_OK) {
        ESP_LOGW(TAG, "add device 0x%02x failed", address_);
        dev_ = nullptr;
        return false;
    }

    uint16_t manufacturer = 0;
    if (!ReadReg16(kRegManufacturer, &manufacturer) || manufacturer != kManufacturerTi) {
        ESP_LOGI(TAG, "no INA226 at 0x%02x (id=0x%04x)", address_, manufacturer);
        i2c_master_bus_rm_device(dev_);
        dev_ = nullptr;
        return false;
    }
    if (!WriteReg16(kRegConfig, kConfigContinuous)) {
        // 芯片在、配置写不进去也还能读，只是速率用默认值
        ESP_LOGW(TAG, "config write failed at 0x%02x", address_);
    }
    present_ = true;
    ESP_LOGI(TAG, "INA226 ready at 0x%02x", address_);
    return true;
}

bool Ina226::WriteReg16(uint8_t reg, uint16_t value) {
    if (dev_ == nullptr) {
        return false;
    }
    uint8_t buf[3] = {reg, static_cast<uint8_t>(value >> 8), static_cast<uint8_t>(value & 0xFF)};
    return i2c_master_transmit(dev_, buf, sizeof(buf), kTimeoutMs) == ESP_OK;
}

bool Ina226::ReadReg16(uint8_t reg, uint16_t* value) {
    if (dev_ == nullptr || value == nullptr) {
        return false;
    }
    if (i2c_master_transmit(dev_, &reg, 1, kTimeoutMs) != ESP_OK) {
        return false;
    }
    uint8_t buf[2] = {0, 0};
    if (i2c_master_receive(dev_, buf, sizeof(buf), kTimeoutMs) != ESP_OK) {
        return false;
    }
    *value = static_cast<uint16_t>((buf[0] << 8) | buf[1]);
    return true;
}

bool Ina226::ReadBusVoltageMv(float* mv) {
    if (mv == nullptr || !present_) {
        return false;
    }
    uint16_t raw = 0;
    if (!ReadReg16(kRegBusVoltage, &raw)) {
        return false;
    }
    *mv = static_cast<float>(raw) * 1.25f;
    return true;
}

bool Ina226::ReadCurrentMa(float* ma) {
    if (ma == nullptr || !present_) {
        return false;
    }
    uint16_t raw = 0;
    if (!ReadReg16(kRegShuntVoltage, &raw)) {
        return false;
    }
    const int16_t shunt_uv = static_cast<int16_t>(raw);  // LSB 2.5 uV，有符号
    if (shunt_ohm_ <= 0.0f) {
        return false;
    }
    // I(mA) = Ushunt(uV) * 2.5 / 1000 / R(ohm) * 1000
    *ma = static_cast<float>(shunt_uv) * 2.5f / 1000.0f / shunt_ohm_ * 1000.0f;
    return true;
}