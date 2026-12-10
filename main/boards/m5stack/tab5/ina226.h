#ifndef TAB5_INA226_H
#define TAB5_INA226_H

#include <driver/i2c_master.h>

#include <cstdint>

// Tab5 的电源监测芯片：INA226（I2C）。
// 只需要两个量：电池组电压（算电量百分比）和电流方向（判断在不在充电）。
class Ina226 {
public:
    Ina226(i2c_master_bus_handle_t bus, uint8_t address);
    ~Ina226();

    // 读厂商 ID 并写配置寄存器；芯片不在或 ID 不对返回 false。
    bool Init();
    bool present() const { return present_; }
    uint8_t address() const { return address_; }

    // 总线电压（mV），LSB 1.25 mV
    bool ReadBusVoltageMv(float* mv);
    // 电流（mA），由分流电压换算；分流电阻默认 5 mΩ，正负表示方向。
    bool ReadCurrentMa(float* ma);
    void SetShuntOhm(float ohm) { shunt_ohm_ = ohm; }

private:
    bool WriteReg16(uint8_t reg, uint16_t value);
    bool ReadReg16(uint8_t reg, uint16_t* value);

    i2c_master_bus_handle_t bus_ = nullptr;
    i2c_master_dev_handle_t dev_ = nullptr;
    uint8_t address_ = 0;
    float shunt_ohm_ = 0.005f;
    bool present_ = false;
};

#endif  // TAB5_INA226_H