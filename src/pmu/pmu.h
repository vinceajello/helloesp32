
#define XPOWERS_CHIP_AXP2101  // AXP2101 Power Management IC
#include "XPowersLib.h"
extern XPowersPMU PMU;

// I2C pins used to talk to the board's helper chip (TCA9554) and touch sensor
#define I2C_SDA 15  // I2C Data wire
#define I2C_SCL 14  // I2C Clock wire

void pmu_init();
