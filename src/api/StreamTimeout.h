#pragma once

#include <cstdlib>
#include <string>

namespace closecrab {

inline long streamIdleTimeoutSeconds() {
    const char* names[] = {
        "CLAUDE_STREAM_IDLE_TIMEOUT_MS",
        "CLOSECRAB_STREAM_IDLE_TIMEOUT_MS"
    };
    for (const char* name : names) {
        if (const char* value = std::getenv(name)) {
            try {
                const long milliseconds = std::stol(value);
                if (milliseconds > 0) {
                    const long seconds = milliseconds / 1000;
                    return seconds < 10 ? 10 : seconds;
                }
            } catch (...) {
                // Ignore malformed overrides and continue with the next source.
            }
        }
    }
    return 300;
}

} // namespace closecrab
