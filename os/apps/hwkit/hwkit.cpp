// hwkit: the small hardware tools in one package.
//
//   gpio     drive and read GPIO pins              (gpio.cpp)
//   i2cscan  scan an I2C bus and name what answers (i2cscan.cpp)
//   pnp      the scan behind `driver scan`         (pnp.cpp, pnpcore.cpp)
//   ws2812   addressable LEDs through PIO          (ws2812.cpp)
//   dht      DHT11 and DHT22 temperature sensors   (dht.cpp)
//
// These were five packages of one command each. They are still the commands people type,
// and every one works as before; they share one download, one version and one slot.
// The OLED panel is not here: it is a display driver (`driver use display oled`) and
// stays its own package.
#include "rpc_app.h"

RPC_APP_VER_FLAGS("hwkit", "1.0", RPC_APP_F_ON_DEMAND);

void gpio_register(void);
void i2cscan_register(void);
void ws2812_register(void);
void pnp_register(void);
void dht_register(void);

extern "C" int app_main(int) {
    gpio_register();
    i2cscan_register();
    ws2812_register();
    pnp_register();
    dht_register();
    return 0;
}
