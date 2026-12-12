#include "native_input_identity.h"

#include <iostream>

int main() {
    const screen_latency::NativeInputIdentity untrusted{-1, false, false};
    const auto requested = screen_latency::applySoftwareSmokeIdentityOverride(untrusted, true);

#if defined(SCREEN_LATENCY_TEST_SMOKE)
    if (requested.deviceId != 1 || !requested.fromSystem || !requested.fixtureAssociated) {
        std::cerr << "Debug smoke identity override was not applied\n";
        return 1;
    }
#else
    if (requested.deviceId != -1 || requested.fromSystem || requested.fixtureAssociated) {
        std::cerr << "Release build accepted a software smoke identity override\n";
        return 1;
    }
#endif

    const screen_latency::NativeInputIdentity trusted{17, true, true};
    const auto unchanged = screen_latency::applySoftwareSmokeIdentityOverride(trusted, false);
    if (unchanged.deviceId != trusted.deviceId || unchanged.fromSystem != trusted.fromSystem ||
        unchanged.fixtureAssociated != trusted.fixtureAssociated) {
        std::cerr << "Disabled smoke mode changed the input identity\n";
        return 1;
    }

    return 0;
}
