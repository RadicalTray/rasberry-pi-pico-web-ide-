#pragma once
#include <Arduino.h>

static void timer(const char *name) {
    static unsigned long prev_time = 0;
    auto now = millis();
    if (name != nullptr) {
        Serial.printf("%s took %d ms\n", name, now - prev_time);
    }
    prev_time = now;
}

static void dumpMemStats() {
    Serial.printf("free heap: %d (%d/%d)\n",
            rp2040.getFreeHeap(),
            rp2040.getUsedHeap(),
            rp2040.getTotalHeap()
    );
    // TODO: lwip heap
    //  requires defined(LWIP_DEBUG)
}

static int getPinMode(uint8_t pin) {
    if (pin >= NUM_DIGITAL_PINS) return -1;

    auto io = pads_bank0_hw->io[pin];
    bool output = gpio_is_dir_out(pin);
    bool pullup = io & (1 << PADS_BANK0_GPIO0_PUE_LSB) ? true : false;
    bool pulldown = io & (1 << PADS_BANK0_GPIO0_PDE_LSB) ? true : false;

    if (output) {
        // fun fact: it's also pulldown
        return OUTPUT;
    } else if (pullup == false && pulldown == false) {
        return INPUT;
    } else if (pullup == true && pulldown == false) {
        return INPUT_PULLUP;
    } else if (pullup == false && pulldown == true) {
        return INPUT_PULLDOWN;
    } else {
        // pullup + pulldown is "bus_keep" mode or something
        return -1;
    }
}
