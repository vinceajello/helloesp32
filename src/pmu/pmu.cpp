
#include "pmu/pmu.h"

XPowersPMU PMU;

void pmu_init() {
    // Inizializza il PMU AXP2101
    PMU.init(Wire, I2C_SDA, I2C_SCL);

    PMU.setALDO1Voltage(3300);
    PMU.enableALDO1();
    PMU.setALDO2Voltage(3300);
    PMU.enableALDO2();
    PMU.setALDO3Voltage(3000);
    PMU.enableALDO3();
    PMU.setALDO4Voltage(3300); // 3300mV for ES8311 Audio Codec AVDD
    PMU.enableALDO4();
    PMU.setBLDO2Voltage(2800);
    PMU.enableBLDO2();
}