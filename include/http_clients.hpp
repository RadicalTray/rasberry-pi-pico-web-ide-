#pragma once
#include <Arduino.h>

void initHttp();
void clearHttp();
int postHttp(const String &url, const String &contentType, const String &body);
int waitHttp(int handle, int *code, String &text);
