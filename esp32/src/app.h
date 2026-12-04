// LuminAqua core: saved state, the lights over Bluetooth, the scheduler and the web API.
#pragma once
#include <WebServer.h>

void appBegin(WebServer &server);  // load state, start Bluetooth, register the page and /api routes
void appLoop();                    // background jobs (curve steps, override expiry, clock sync); call often
bool timeValid();                  // true once the clock is set (internet time or the DS3231)
