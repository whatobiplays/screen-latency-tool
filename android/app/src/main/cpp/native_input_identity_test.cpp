#include "native_input_identity.h"

#include <iostream>

int main() {
    const screen_latency::NativeInputIdentity untrusted{-1, false, false};
    const auto requested = screen_latency::applySoftwareSmokeIdentityOverride(untrusted, true);
    const screen_latency::NativeInputIdentity systemInput{23, true, false};
    const auto systemRequested =
        screen_latency::applySoftwareSmokeIdentityOverride(systemInput, true);

#if defined(SCREEN_LATENCY_TEST_SMOKE)
    if (requested.deviceId != 1 || requested.fromSystem != untrusted.fromSystem ||
        !requested.fixtureAssociated) {
        std::cerr << "Smoke override changed native provenance or missed fixture association\n";
        return 1;
    }
    if (systemRequested.deviceId != systemInput.deviceId ||
        systemRequested.fromSystem != systemInput.fromSystem ||
        !systemRequested.fixtureAssociated) {
        std::cerr << "Smoke override changed the received system-input flag\n";
        return 1;
    }
#else
    if (requested.deviceId != -1 || requested.fromSystem || requested.fixtureAssociated ||
        systemRequested.deviceId != systemInput.deviceId ||
        systemRequested.fromSystem != systemInput.fromSystem ||
        systemRequested.fixtureAssociated != systemInput.fixtureAssociated) {
        std::cerr << "Release build accepted a software smoke identity override\n";
        return 1;
    }
#endif

    const auto unchanged = screen_latency::applySoftwareSmokeIdentityOverride(untrusted, false);
    if (unchanged.deviceId != untrusted.deviceId || unchanged.fromSystem != untrusted.fromSystem ||
        unchanged.fixtureAssociated != untrusted.fixtureAssociated) {
        std::cerr << "Disabled smoke mode changed the input identity\n";
        return 1;
    }

    const screen_latency::NativeInputIdentity nonSystemInput{17, false, true};
    const auto preservedProvenance =
        screen_latency::applySoftwareSmokeIdentityOverride(nonSystemInput, true);
    if (preservedProvenance.deviceId != nonSystemInput.deviceId ||
        preservedProvenance.fromSystem != nonSystemInput.fromSystem ||
        preservedProvenance.fixtureAssociated != nonSystemInput.fixtureAssociated) {
        std::cerr << "Smoke override did not preserve the supplied identity fields\n";
        return 1;
    }

    return 0;
}
