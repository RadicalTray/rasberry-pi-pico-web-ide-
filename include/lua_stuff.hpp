#pragma once

#include <Arduino.h>

void initLua();
void runLua(String code);
void stopLua();
bool checkLua();
