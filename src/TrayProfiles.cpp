#include "MainComponent.h"
#include "OutputSwitch.h"
#include "ProfileArchive.h"
#include <stdexcept>

namespace soundee {
namespace {
class TraySettingsPanel final : public juce::Component {
public:
    struct Row {
        juce::String id, outputGuid;
        juce::ToggleButton included;
        juce::Label output;
        juce::Slider inactive, active;
    };
    TraySettingsPanel(const ListeningProfiles& library, const std::vector<OutputEndpoint>& outputs,
        std::function<juce::Result(bool, const std::vector<std::unique_ptr<Row>>&)> save)
        : onSave(std::move(save)) {
        setLookAndFeel(&look);
        addAndMakeVisible(enabled); enabled.setToggleState(library.traySwitchEnabled, juce::dontSendNotification);
        addAndMakeVisible(explanation); explanation.setText("Choose the profiles for left-click cycling, in sidebar order. Each click switches the Windows output and applies the volumes below. Right-click the tray icon to open Soundee.", juce::dontSendNotification);
        explanation.setColour(juce::Label::textColourId, ui::muted);
        addAndMakeVisible(profileHeader); profileHeader.setText("Profiles / playback devices", juce::dontSendNotification);
        addAndMakeVisible(inactiveHeader); inactiveHeader.setText("When leaving", juce::dontSendNotification);
        addAndMakeVisible(activeHeader); activeHeader.setText("When entering", juce::dontSendNotification);
        viewport.setViewedComponent(&list, false); addAndMakeVisible(viewport);
        for (const auto& preset : library.presets) {
            auto row = std::make_unique<Row>(); row->id = preset.id; row->outputGuid = preset.outputGuid;
            row->included.setButtonText(preset.name); row->included.setToggleState(preset.trayCycle, juce::dontSendNotification);
            row->included.setEnabled(preset.outputGuid.isNotEmpty());
            row->included.setTooltip(preset.name + "\n" + (preset.outputName.isEmpty() ? "Link a Playback device in the main window first." : preset.outputName));
            bool connected = false;
            for (const auto& output : outputs) if (output.guid.equalsIgnoreCase(preset.outputGuid)) connected = true;
            const auto outputName = preset.outputName.isEmpty() ? juce::String("Linked playback device") : preset.outputName;
            row->output.setText(preset.outputGuid.isEmpty() ? "Link a playback device first"
                : outputName + (connected ? "" : " (disconnected; skipped)"), juce::dontSendNotification);
            row->output.setTooltip(row->output.getText());
            row->output.setColour(juce::Label::textColourId, ui::muted); row->output.setFont(13.f);
            for (auto* slider : {&row->inactive, &row->active}) {
                slider->setRange(0, 100, 1); slider->setSliderStyle(juce::Slider::IncDecButtons);
                slider->setTextBoxStyle(juce::Slider::TextBoxLeft, false, 65, 28);
                slider->setTextValueSuffix("%"); slider->setScrollWheelEnabled(false);
                list.addAndMakeVisible(slider);
            }
            row->inactive.setValue(preset.trayInactiveVolume, juce::dontSendNotification);
            row->active.setValue(preset.trayActiveVolume, juce::dontSendNotification);
            row->inactive.setTooltip("Windows volume for this profile's output when you leave it through the tray. 0% also mutes it.");
            row->active.setTooltip("Windows volume for this profile's output when you enter it through the tray. A nonzero value also unmutes it.");
            list.addAndMakeVisible(row->included); list.addAndMakeVisible(row->output);
            rows.push_back(std::move(row));
        }
        addAndMakeVisible(error); error.setColour(juce::Label::textColourId, ui::pink);
        addAndMakeVisible(saveButton); addAndMakeVisible(cancelButton);
        saveButton.onClick = [this] {
            for (const auto& row : rows) { row->inactive.hideTextBox(false); row->active.hideTextBox(false); }
            int count = 0; for (const auto& row : rows) if (row->included.getToggleState() && row->outputGuid.isNotEmpty()) ++count;
            if (enabled.getToggleState() && count < 2) { error.setText("Select at least two profiles with linked playback devices.", juce::dontSendNotification); return; }
            const auto saved = onSave(enabled.getToggleState(), rows);
            if (saved.failed()) { error.setText(saved.getErrorMessage(), juce::dontSendNotification); return; }
            close();
        };
        cancelButton.onClick = [this] { close(); };
        setSize(690, juce::jlimit(370, 650, 225 + static_cast<int>(rows.size()) * 68));
    }
    ~TraySettingsPanel() override { viewport.setViewedComponent(nullptr, false); setLookAndFeel(nullptr); }
    void runChecks(const juce::File& folder) {
        const auto require = [](bool value, const char* reason) { if (!value) throw std::runtime_error(reason); };
        enabled.setToggleState(true, juce::dontSendNotification);
        for (const auto& row : rows) row->included.setToggleState(false, juce::dontSendNotification);
        saveButton.onClick(); require(error.getText().isNotEmpty(), "Tray settings allowed an empty cycle");
        rows[0]->included.setToggleState(true, juce::dontSendNotification);
        rows[1]->included.setToggleState(true, juce::dontSendNotification);
        rows[0]->active.setValue(25, juce::dontSendNotification);
        rows[1]->active.setValue(45, juce::dontSendNotification);
        rows[1]->inactive.setValue(4, juce::dontSendNotification);
        error.setText({}, juce::dontSendNotification);
        auto stream = folder.getChildFile("tray-settings.png").createOutputStream();
        require(stream != nullptr, "Cannot write tray settings preview"); stream->setPosition(0); stream->truncate();
        require(juce::PNGImageFormat().writeImageToStream(createComponentSnapshot(getLocalBounds(), true, 1.5f), *stream), "Cannot render tray settings preview");
        rows[1]->active.setValue(30, juce::dontSendNotification); rows[1]->active.showTextBox();
        bool edited = false;
        for (auto* child : rows[1]->active.getChildren()) if (auto* label = dynamic_cast<juce::Label*>(child)) {
            if (auto* editor = label->getCurrentTextEditor()) { editor->setText("45%", false); edited = true; }
        }
        require(edited, "Cannot exercise typed tray volume");
        saveButton.onClick();
        require(error.getText().isEmpty(), "Tray settings reported a successful save as a failure");
        const auto success = onSave;
        onSave = [](bool, const auto&) { return juce::Result::fail("Simulated storage failure. Retry."); };
        saveButton.onClick();
        require(error.getText().contains("storage failure"), "Tray dialog hid a failed save");
        onSave = success;
    }
    void paint(juce::Graphics& g) override { g.fillAll(ui::background); }
    void resized() override {
        enabled.setBounds(18, 12, getWidth() - 36, 30);
        explanation.setBounds(18, 45, getWidth() - 36, 60);
        profileHeader.setBounds(18, 110, 365, 26);
        inactiveHeader.setBounds(410, 110, 115, 26); activeHeader.setBounds(543, 110, 115, 26);
        viewport.setBounds(18, 140, getWidth() - 36, getHeight() - 225);
        list.setSize(viewport.getWidth() - viewport.getScrollBarThickness(), static_cast<int>(rows.size()) * 68);
        int y = 0;
        for (const auto& row : rows) {
            row->included.setBounds(0, y, 375, 30); row->output.setBounds(25, y + 29, 350, 24);
            row->inactive.setBounds(392, y + 10, 110, 30); row->active.setBounds(525, y + 10, 110, 30); y += 68;
        }
        error.setBounds(18, getHeight() - 80, getWidth() - 36, 30);
        cancelButton.setBounds(getWidth() - 218, getHeight() - 43, 90, 30);
        saveButton.setBounds(getWidth() - 116, getHeight() - 43, 98, 30);
    }
private:
    void close() { if (auto* dialog = findParentComponentOfClass<juce::DialogWindow>()) dialog->exitModalState(0); }
    ui::LookAndFeel look;
    juce::ToggleButton enabled {"Left-click tray icon to switch profiles"};
    juce::Label explanation, profileHeader, inactiveHeader, activeHeader, error;
    juce::Component list;
    juce::Viewport viewport;
    std::vector<std::unique_ptr<Row>> rows;
    juce::TextButton saveButton {"Save"}, cancelButton {"Cancel"};
    std::function<juce::Result(bool, const std::vector<std::unique_ptr<Row>>&)> onSave;
};
}
void MainComponent::showTraySettings() {
    auto safe = juce::Component::SafePointer<MainComponent>(this);
    juce::DialogWindow::LaunchOptions dialog; dialog.dialogTitle = "Tray profile switching";
    dialog.dialogBackgroundColour = ui::background;
    dialog.content.setOwned(new TraySettingsPanel(library, availableOutputs, [safe](bool enabled, const auto& rows) {
        if (!safe) return juce::Result::fail("Soundee is closing.");
        const auto writable = safe->recoverProfileLibrary(); if (writable.failed()) return writable;
        auto edited = safe->library; edited.traySwitchEnabled = enabled;
        for (auto& preset : edited.presets) for (const auto& row : rows) if (row->id == preset.id) {
            preset.trayCycle = row->included.getToggleState() && preset.outputGuid.isNotEmpty();
            preset.trayInactiveVolume = static_cast<int>(row->inactive.getValue());
            preset.trayActiveVolume = static_cast<int>(row->active.getValue()); break;
        }
        return safe->saveTrayConfiguration(edited);
    }));
    dialog.useNativeTitleBar = true; dialog.resizable = false; dialog.launchAsync();
}
juce::Result MainComponent::saveTrayConfiguration(const ListeningProfiles& edited) {
    saveSelectedPreset(); const auto previous = library;
    // Only copy tray fields: a Windows device change can select a new profile
    // while the dialog is open. Keep that selection and all current EQ edits.
    library.traySwitchEnabled = edited.traySwitchEnabled;
    for (auto& preset : library.presets) for (const auto& row : edited.presets) if (preset.id == row.id) {
        preset.trayCycle = row.trayCycle && preset.outputGuid.isNotEmpty();
        preset.trayInactiveVolume = row.trayInactiveVolume; preset.trayActiveVolume = row.trayActiveVolume; break;
    }
    const auto result = saveSettings(false);
    if (result.failed()) {
        library = previous;
        if (preferences) preferences->setValue("listeningProfiles", previous.serialize());
        logs.event("desktop", "desktop.tray.settings.failed", "[Desktop] Tray settings could not be saved", "failed");
        return result;
    }
    rebuildProfileList(); recordDesktopEvent("desktop.tray.settings.changed", "Tray profile switching settings saved");
    return result;
}
juce::Result MainComponent::cycleTrayProfile() {
    if (noDevice || !library.traySwitchEnabled) return juce::Result::ok();
    return cycleTrayProfileWith(SystemEq::outputs(), OutputSwitch::activate);
}
juce::Result MainComponent::cycleTrayProfileWith(std::vector<OutputEndpoint> outputs,
    const std::function<juce::Result(const juce::String&, int, int)>& activate,
    const std::function<juce::Result(int)>& select) {
    if (!libraryWritable) return juce::Result::fail("Profile storage is read-only. Open Soundee to recover your profile library first.");
    juce::StringArray connected; for (const auto& output : outputs) if (output.id.isNotEmpty()) connected.add(output.guid);
    const auto index = library.nextTrayPreset(connected);
    if (index < 0) return juce::Result::fail("No other selected tray profile has a connected playback device. Open Tray profile switching to choose profiles, or reconnect a device.");
    const auto target = library.presets[static_cast<size_t>(index)];
    // Without a profile for the outgoing device there is no configured leaving
    // volume, so leave that device's Windows volume and mute state alone.
    OutputEndpoint destination; int inactiveVolume = OutputSwitch::keepVolume;
    for (const auto& output : outputs) {
        if (output.guid.equalsIgnoreCase(target.outputGuid)) destination = output;
        if (output.isDefault) {
            const auto* previous = library.selected();
            if (!previous || !previous->outputGuid.equalsIgnoreCase(output.guid)) {
                const auto prior = library.forOutput(output.guid);
                previous = prior >= 0 ? &library.presets[static_cast<size_t>(prior)] : nullptr;
            }
            if (previous) inactiveVolume = previous->trayInactiveVolume;
        }
    }
    const auto result = activate(destination.id, inactiveVolume, target.trayActiveVolume);
    if (result.failed()) return result;
    // Consume the synchronous switch ourselves; Windows' queued notification
    // must not reselect a different profile linked to the same endpoint.
    for (auto& output : outputs) output.isDefault = output.id == destination.id;
    availableOutputs = std::move(outputs); lastDefaultGuid = destination.guid;
    if (pendingProfileId.isNotEmpty()) pendingActivationCancelled = true;
    const auto synchronized = select ? select(index) : selectPreset(index, false, false);
    if (synchronized.failed()) {
        logs.event("desktop", "desktop.tray.eq.failed", "[Desktop] Windows output switched but EQ update failed", "degraded",
            fields({{"profile_id", target.id}, {"endpoint_guid", destination.guid}}));
        return juce::Result::fail("Windows output switched to " + destination.name + " at " + juce::String(target.trayActiveVolume)
            + "%, but EQ could not be updated. " + synchronized.getErrorMessage());
    }
    status = "Tray: " + target.name + " | " + destination.name + " | " + juce::String(target.trayActiveVolume) + "%";
    logs.event("desktop", "desktop.tray.profile.changed", "[Desktop] Tray profile and Windows output switched", "success",
        fields({{"profile_id", target.id}, {"endpoint_guid", destination.guid}, {"active_volume", target.trayActiveVolume}, {"inactive_volume", inactiveVolume}}));
    const auto note = target.calibrationPath.isNotEmpty() && profile->flatResponse ? " | calibration unavailable"
        : systemEnabled && !noDevice && !systemState.configured ? " | EQ needs setup" : "";
    status += note;
    if (onAutomaticProfileChanged) onAutomaticProfileChanged(target.name, destination.name + " (" + juce::String(target.trayActiveVolume) + "%)" + note);
    return juce::Result::ok();
}
void MainComponent::runTrayProfileChecks(const juce::File& folder) {
    const auto require = [](bool value, const char* reason) { if (!value) throw std::runtime_error(reason); };
    require(noDevice, "Tray checks must preserve live audio"); folder.createDirectory();
    MainComponent switching(true, folder.getChildFile("logs")); switching.stopTimer();
    OutputEndpoint speakers, headphones, other;
    speakers.id = "speakers-id"; speakers.guid = "speakers-guid"; speakers.name = "Speakers"; speakers.isDefault = true;
    headphones.id = "headphones-id"; headphones.guid = "headphones-guid"; headphones.name = "Headphones";
    other.id = "other-id"; other.guid = "other-guid"; other.name = "Other output";
    ListeningPreset a, b, offline, unchecked;
    a.name = "Speakers"; a.outputGuid = speakers.guid; a.outputName = speakers.name; a.trayCycle = true; a.trayActiveVolume = 25;
    b.name = "Headphones"; b.outputGuid = headphones.guid; b.outputName = headphones.name; b.trayCycle = true;
    b.trayActiveVolume = 45; b.trayInactiveVolume = 4; b.settings.headroomOffset = -4;
    offline.name = "Disconnected"; offline.outputGuid = "offline-guid"; offline.outputName = "Disconnected output"; offline.trayCycle = true;
    unchecked.name = "Excluded"; unchecked.outputGuid = other.guid; unchecked.outputName = other.name;
    switching.library.presets = {a, b, offline, unchecked}; switching.library.selectedId.clear(); switching.selectPreset(0);
    switching.library.traySwitchEnabled = true;
    int callbacks = 0, activations = 0; juce::String activated; int leaving = -1, entering = -1;
    switching.onAutomaticProfileChanged = [&](const auto&, const auto&) { ++callbacks; };
    const auto activate = [&](const juce::String& id, int inactive, int active) {
        ++activations; activated = id; leaving = inactive; entering = active; return juce::Result::ok();
    };
    require(switching.cycleTrayProfileWith({speakers, headphones, other}, activate).wasOk()
        && switching.library.selectedId == b.id && activated == headphones.id && leaving == 0 && entering == 45
        && switching.settings().headroomOffset == -4, "Tray switch failed to coordinate profile, Windows device and per-profile volume");
    switching.handleDefaultOutput(headphones);
    require(callbacks == 1 && switching.library.selectedId == b.id, "Windows notification overrode the tray-selected profile");
    speakers.isDefault = false; headphones.isDefault = true;
    switching.library.followWindows = false;
    require(switching.cycleTrayProfileWith({speakers, headphones, other}, activate).wasOk()
        && switching.library.selectedId == a.id && activated == speakers.id && leaving == 4 && entering == 25 && !switching.library.followWindows,
        "Tray cycle failed to wrap, skip disconnected/unchecked profiles or use outgoing profile volume");
    const auto selected = switching.library.selectedId; const auto defaultGuid = switching.lastDefaultGuid;
    require(switching.cycleTrayProfileWith({speakers, headphones}, [](const auto&, int, int) { return juce::Result::fail("Device disconnected"); }).failed()
        && switching.library.selectedId == selected && switching.lastDefaultGuid == defaultGuid && callbacks == 2, "Failed Windows switch changed the selected profile or notified success");
    const auto count = activations;
    require(switching.cycleTrayProfileWith({speakers, other}, activate).failed() && activations == count, "Unavailable cycle attempted to change live audio");
    const auto eqFailure = switching.cycleTrayProfileWith({speakers, headphones}, activate, [&](int index) {
        switching.selectPreset(index); return juce::Result::fail("Simulated EQ configuration failure");
    });
    require(eqFailure.failed() && eqFailure.getErrorMessage().contains("Windows output switched")
        && eqFailure.getErrorMessage().contains("EQ could not be updated") && callbacks == 2,
        "EQ failure after switching outputs was reported as a successful tray switch");
    bool saved = false;
    TraySettingsPanel panel(switching.library, switching.availableOutputs, [&](bool enabled, const auto& rows) {
        require(enabled && rows[0]->included.getToggleState() && rows[1]->included.getToggleState()
            && rows[0]->active.getValue() == 25 && rows[1]->active.getValue() == 45 && rows[1]->inactive.getValue() == 4,
            "Tray settings lost profile selection or independent volumes"); saved = true; return juce::Result::ok();
    });
    panel.runChecks(folder); require(saved, "Tray settings Save did not apply preferences");
    const auto archive = folder.getChildFile("tray-selected.soundee");
    require(ProfileArchive::write(switching.library, archive).wasOk(), "Cannot create tray import fixture");
    const auto existing = switching.getNumRows();
    require(switching.importBackup(archive).wasOk(), "Cannot import tray profile fixture");
    for (int i = existing; i < switching.getNumRows(); ++i) require(!switching.library.presets[static_cast<size_t>(i)].trayCycle,
        "Imported profiles silently joined the existing tray cycle");
    require(switching.library.presets[existing + 1].trayActiveVolume == 45 && switching.library.presets[existing + 1].trayInactiveVolume == 4,
        "Import lost saved tray volumes");
    const auto settingsFile = folder.getChildFile("settings/Soundee.settings");
    switching.preferences = std::make_unique<juce::PropertiesFile>(settingsFile, switching.propertyOptions);
    auto edited = switching.library; edited.presets[0].trayActiveVolume = 51;
    require(switching.saveTrayConfiguration(edited).wasOk(), "Tray settings did not save");
    juce::PropertiesFile reread(settingsFile, switching.propertyOptions); ListeningProfiles reopened;
    require(reopened.restore(reread.getValue("listeningProfiles")).wasOk() && reopened.traySwitchEnabled
        && reopened.presets[0].trayActiveVolume == 51 && reopened.presets[1].trayInactiveVolume == 4,
        "Tray volumes did not survive reopening the saved settings");
    switching.preferences.reset();
    const auto blocked = folder.getChildFile("not-a-directory");
    require(blocked.replaceWithText("blocked"), "Cannot create failed-save fixture");
    switching.preferences = std::make_unique<juce::PropertiesFile>(blocked.getChildFile("Soundee.settings"), switching.propertyOptions);
    const auto before = switching.library.serialize(); edited.presets[0].trayActiveVolume = 67;
    require(switching.saveTrayConfiguration(edited).failed() && switching.library.serialize() == before,
        "Failed tray settings save changed the live configuration");
    switching.preferences.reset();
    require(folder.getChildFile("result.json").replaceWithText(juce::JSON::toString(fields({{"passed", true},
        {"profile_output_volume_coordinated", true}, {"failed_switch_preserves_selection", true},
        {"follow_windows_retains_tray_selection", true}, {"settings_dialog_checked", true}, {"live_audio_preserved", true},
        {"failed_save_preserves_configuration", true}, {"saved_volumes_survive_restart", true}, {"imported_profiles_excluded", true},
        {"eq_failure_reported_without_success_notification", true}, {"typed_volume_committed_on_save", true}}))), "Cannot save tray integration checks");
}
}
