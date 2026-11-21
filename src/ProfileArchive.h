#pragma once
#include "ListeningProfiles.h"

namespace soundee {
class ProfileArchive {
public:
    // Shared by write() and read() so every backup Soundee writes can be imported.
    // ZIP archives written without ZIP64 must stay below 4 GiB.
    static constexpr juce::int64 maxCalibrationBytes = 128ll * 1024 * 1024;
    static constexpr juce::int64 maxTotalCalibrationBytes = 3584ll * 1024 * 1024;
    static constexpr juce::int64 maxArchiveBytes = 3840ll * 1024 * 1024;
    static juce::Result retainCalibration(const juce::File& source, const juce::File& store, juce::File& retained);
    static juce::Result write(const ListeningProfiles&, const juce::File& archive);
    static juce::Result read(const juce::File& archive, const juce::File& store, ListeningProfiles&);
};
}
