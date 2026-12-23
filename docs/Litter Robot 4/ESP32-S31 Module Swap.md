# ESP32-S31 module swap (experimental)

The LR4 mainboard carries an ESP32-WROOM-32E. One robot runs this firmware on an **ESP32-S31-WROOM-1-N16R16V** (16 MB flash, 16 MB PSRAM) soldered into the same footprint, for the memory headroom. This page is what that build needed. It has run on one robot since December 2026, so treat it as a tested-once recipe, not a supported option.

## Which pads to solder

The S31 module is a little longer than the 32E. Its two side rows line up pad 1 to pad 1, but the right-hand side is numbered two higher than the 32E's, and the bottom row doesn't line up at all. So solder only these five pads and mask the rest (Kapton tape works):

| S31 pad | S31 pin | Goes to 32E pad | Use |
|---|---|---|---|
| 1 | GND | 1 | Ground |
| 2 | 3V3 | 2 | Power |
| 3 | EN | 3 | Enable |
| 31 | IO45 | 29 | UART RX from the PIC |
| 33 | IO47 | 31 | UART TX to the PIC |

- **Fit a 10 kΩ pull-up from the 32E's GPIO17 pad to 3.3 V.** The S31 pad that lands there is masked, and the PIC won't start without the pull-up. See the [UART Reference](UART%20Reference.md).
- **Wire I2C to the module directly:** SCL to pad 13 (GPIO33) and SDA to pad 14 (GPIO34). The board's J5 I2C pads are under masked pads.
- **Flash the module before you fit it.** Its boot and serial pins are masked, so after that the only way to update it is over the air.

## Config

BSEC2 has no build for the S31, so use [`packages/litter-robot4/bme688-no-bsec.yaml`](../../packages/litter-robot4/bme688-no-bsec.yaml) in place of the BSEC2 sections (see the README). Then add or override:

```yaml
esp32:
  board: esp32-s31-devkitc-1
  variant: esp32s31
  flash_size: 16MB
  framework:
    type: esp-idf
    advanced:
      flash_chip: generic
    sdkconfig_options:
      CONFIG_SPIRAM_USE_MALLOC: y
      CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL: "1024"
      CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP: y
      CONFIG_BT_ALLOCATION_FROM_SPIRAM_FIRST: y
      CONFIG_BT_BLE_DYNAMIC_ENV_MEMORY: y

# Conservative speed for the early (rev 0.0) chips.
psram:
  mode: octal
  speed: 100MHz

logger:
  hardware_uart: UART0

uart:
  - id: !extend uart_bus
    tx_pin: GPIO47
    rx_pin: GPIO45

i2c:
  id: i2c_bus
  sda: GPIO34
  scl: GPIO33
```

- The firmware prints nothing on UART0 once it's running, so read logs over the API (`esphome logs`, or the dashboard).
- If the dashboard keeps trying the old module's address for OTA updates, set `wifi: use_address:` to the S31's own address.
- With 16 MB of PSRAM you can raise `clowder_queue_size` and `lr4_trace_frames` well past their defaults (128 and 512 work).

## Power for add-on boards

J1, the wiring-harness connector, carries 15 V. On the top row, counting from the left with the connector viewed from the back, the 2nd pin is GND and the 3rd is 15 V. These positions were measured with a meter; there is no official J1 pinout.

- Step the 15 V down with a buck converter before feeding an add-on board. An LTE modem needs about 2 A peaks at 5 V.
- How much current this rail can spare, and whether it also feeds the drum motor, has not been checked.
- Tie the add-on's ground to J1's GND so UART lines share a ground with the module.
