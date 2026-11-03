#pragma once
#include <JuceHeader.h>

namespace soundee {
class OutputSwitch {
public:
    static juce::Result activate(const juce::String& endpointId, int inactiveVolume, int activeVolume);
    // Uses a simulated backend for mutations; native checks only read Windows state.
    static juce::var runChecks();
};
}
