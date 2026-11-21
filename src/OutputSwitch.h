#pragma once
#include <JuceHeader.h>

namespace soundee {
class OutputSwitch {
public:
    // Pass keepVolume as inactiveVolume to leave the outgoing device untouched.
    static constexpr int keepVolume = -1;
    static juce::Result activate(const juce::String& endpointId, int inactiveVolume, int activeVolume);
    // Uses a simulated backend for mutations; native checks only read Windows state.
    static juce::var runChecks();
};
}
