MCU_VARIANT = nrf52840
CFLAGS += -DCFG_TUSB_MCU=OPT_MCU_NRF5X
CFLAGS += -DNRF52840_XXAA

# flash using jlink
flash: flash-jlink
