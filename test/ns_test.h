#pragma once

#include "ns_type.h"
#include "ns_json.h"
#include <stdlib.h>

// A failed expectation must also fail the test executable in release builds.
#define ns_expect(t, e) do {                 \
    if (!(t)) {                              \
        ns_error("FAILED", e "\n");          \
        exit(EXIT_FAILURE);                  \
    }                                        \
    ns_info("PASS", e "\n");                 \
} while (0)
