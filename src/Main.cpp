#include "MainComponent.h"
#include "SystemEq.h"
#include "ResponseComparison.h"
#include "BinaryData.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#if JUCE_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace soundee {
void require(bool condition, const char* reason) { if (!condition) throw std::runtime_error(reason); }
void runFeatureChecks(const Profile&, const juce::File&, juce::StringArray&);
void runAdvancedChecks(const Profile&, const juce::File&, juce::StringArray&);

int selfTest(const juce::File& input, const juce::File& folder) {
    folder.createDirectory(); Diagnostics logs(folder.getChildFile("logs"));
    const auto start = juce::Time::getMillisecondCounterHiRes(); const auto request = juce::Uuid().toString();
    juce::StringArray passed;
    auto check = [&](const char* title, auto function) { function(); passed.add(title); };
    try {
        auto profile = Profile::load(input); Settings settings;
        check("Profile structure and independent decoded baseline", [&] {
            require(profile.curves[0].points.size() == 355, "Wrong point count");
            require(std::abs(profile.curves[0].points.front().frequency - 20) < 1e-8, "Wrong first frequency");
            auto baselineFile = input.getSiblingFile("expected.json");
            if (!baselineFile.existsAsFile()) baselineFile = input.getParentDirectory().getParentDirectory()
                .getChildFile("decoded/yamaha-hs8/profile.json");
            require(baselineFile.existsAsFile(), "Decoded baseline missing");
            auto baseline = juce::JSON::parse(baselineFile.loadFileAsString());
            auto arrays = baseline["eq_block"]["curves"];
            for (int c = 0; c < 4; ++c) for (int i = 0; i < 355; ++i) {
                auto point = arrays[c]["points"][i]; const auto actual = profile.curves[static_cast<size_t>(c)].points[static_cast<size_t>(i)];
                require(std::abs(actual.frequency - static_cast<double>(point["frequency_hz"])) < 1e-9, "Baseline frequency mismatch");
                require(std::abs(actual.db - static_cast<double>(point["value_db"])) < 1e-9, "Baseline dB mismatch");
                require(std::abs(actual.extra - static_cast<double>(point["third_value_unverified"])) < 1e-9, "Baseline extra mismatch");
            }
        });
        check("Malformed and unsupported files fail cleanly", [&] {
            auto bad = folder.getChildFile("invalid.swproj"); bad.replaceWithText("not a calibration profile");
            bool failed = false; try { Profile::load(bad); } catch (...) { failed = true; }
            require(failed, "Malformed profile was accepted");
            juce::MemoryBlock bytes; require(input.loadFileAsData(bytes), "Could not read fixture");
            const std::string contents(static_cast<const char*>(bytes.getData()), bytes.getSize());
            const auto eqOffset = contents.find("</ProjectHeader>") + std::strlen("</ProjectHeader>") + 1;
            static_cast<char*>(bytes.getData())[eqOffset + 4] = 9;
            auto other = folder.getChildFile("unsupported.swproj"); other.replaceWithData(bytes.getData(), bytes.getSize());
            failed = false; try { Profile::load(other); } catch (...) { failed = true; }
            require(failed, "Unsupported version was accepted");
            logs.event("profile", "profile.load.failed", "[Profile] Invalid fixture rejected", "failed", {}, request, 0, "invalid_profile");
        });
        check("Boost limits, taper, amount and channel swap", [&] {
            require(std::abs(correctionDb(profile, 0, 20, settings)) < 1e-8, "Low taper failed");
            for (int c = 0; c < 2; ++c) for (double f = 20; f < 22000; f *= 1.01)
                require(correctionDb(profile, c, f, settings) <= 6.00001, "Boost limit exceeded");
            auto zero = settings; zero.amount = 0;
            require(correctionDb(profile, 1, 1000, zero) == 0, "Zero strength is not flat");
            auto swapped = settings; swapped.swap = true;
            require(std::abs(correctionDb(profile, 0, 1000, swapped) - correctionDb(profile, 1, 1000, settings)) < 1e-9, "Swap failed");
        });
        double maximumError = 0;
        check("FIR magnitude matches target at 44.1, 48 and 96 kHz", [&] {
            for (double rate : {44100., 48000., 96000.}) {
                auto filters = designFilters(profile, settings, rate);
                juce::dsp::FFT fft(14); std::vector<std::complex<float>> data(16384), spectrum(16384);
                for (int c = 0; c < 2; ++c) {
                    for (int i = 0; i < 16384; ++i) data[static_cast<size_t>(i)] = {filters.impulse.getSample(c, i), 0};
                    fft.perform(data.data(), spectrum.data(), false);
                    for (int bin = 1; bin < 8192; ++bin) {
                        double f = bin * rate / 16384; if (f < 40 || f > 16000) continue;
                        double actual = 20 * std::log10(std::abs(spectrum[static_cast<size_t>(bin)]));
                        maximumError = std::max(maximumError, std::abs(actual - correctionDb(profile, c, f, settings)));
                    }
                }
                require(filters.preampDb <= 0, "Headroom boosts output");
            }
            require(maximumError < 0.1, "FIR does not match the target within 0.1 dB");
        });
        check("Stereo convolution produces distinct calibrated channels", [&] {
            auto filters = designFilters(profile, settings, 48000);
            juce::dsp::Convolution convolution;
            convolution.loadImpulseResponse(std::move(filters.impulse), 48000,
                juce::dsp::Convolution::Stereo::yes, juce::dsp::Convolution::Trim::no,
                juce::dsp::Convolution::Normalise::no);
            convolution.prepare({48000, 512, 2});
            juce::AudioBuffer<float> buffer(2, 512); double sum[2] {}, reference = 0;
            for (int block = 0; block < 256; ++block) {
                for (int i = 0; i < 512; ++i) {
                    float value = static_cast<float>(0.1 * std::sin(2 * juce::MathConstants<double>::pi * 1000 * (block * 512 + i) / 48000));
                    for (int c = 0; c < 2; ++c) buffer.setSample(c, i, value);
                    if (block > 128) reference += value * value;
                }
                auto audio = juce::dsp::AudioBlock<float>(buffer); juce::dsp::ProcessContextReplacing<float> context(audio);
                convolution.process(context);
                if (block > 128) for (int c = 0; c < 2; ++c) for (int i = 0; i < 512; ++i)
                    sum[c] += buffer.getSample(c, i) * buffer.getSample(c, i);
            }
            for (int c = 0; c < 2; ++c) {
                double actual = 10 * std::log10(sum[c] / reference);
                require(std::abs(actual - correctionDb(profile, c, 1000, settings)) < 0.15, "Convolution channel response mismatch");
            }
        });
        check("Windows EQ and floating-point stereo FIR exports", [&] {
            require(exportApo(profile, settings, folder.getChildFile("soundee.txt")).wasOk(), "EQ export failed");
            auto text = folder.getChildFile("soundee.txt").loadFileAsString();
            require(text.contains("Channel: L") && text.contains("Channel: R") && text.contains("Preamp: -"), "Missing stereo EQ/headroom");
            auto filters = designFilters(profile, settings, 48000);
            auto file = folder.getChildFile("soundee-stereo.wav");
            require(exportImpulse(filters, file).wasOk(), "FIR export failed");
            juce::WavAudioFormat wav; auto reader = std::unique_ptr<juce::AudioFormatReader>(wav.createReaderFor(file.createInputStream().release(), true));
            require(reader && reader->numChannels == 2 && reader->usesFloatingPointData && reader->lengthInSamples == 16384, "Invalid FIR format");
            juce::AudioBuffer<float> read(2, 16384); reader->read(&read, 0, 16384, 0, true, true);
            const auto gain = juce::Decibels::decibelsToGain(static_cast<float>(filters.preampDb));
            for (int c = 0; c < 2; ++c) for (int i = 0; i < 16384; ++i)
                require(std::abs(read.getSample(c, i) - filters.impulse.getSample(c, i) * gain) < 1e-7, "FIR export changed stereo gain");
        });
        runFeatureChecks(profile, folder, passed);
        runAdvancedChecks(profile, folder, passed);
        logs.event("qa", "qa.completed", "[QA] Core validation passed", "success",
            fields({{"checks", passed.size()}, {"maximum_fir_error_db", maximumError}}), request,
            juce::Time::getMillisecondCounterHiRes() - start);
        juce::Array<juce::var> names; for (auto& name : passed) names.add(name);
        folder.getChildFile("result.json").replaceWithText(juce::JSON::toString(fields({{"passed", true}, {"checks", names}, {"maximum_fir_error_db", maximumError}})));
        return 0;
    } catch (const std::exception& error) {
        logs.event("qa", "qa.failed", "[QA] Core validation failed", "failed", fields({{"reason", error.what()}}), request,
            juce::Time::getMillisecondCounterHiRes() - start, "assertion_failed");
        folder.getChildFile("result.json").replaceWithText(juce::JSON::toString(fields({{"passed", false}, {"reason", error.what()}, {"checks_before_failure", passed.size()}})));
        return 1;
    }
}

// Isolated QA modes. Each uses its own folders, so it may run beside the app.
// --smoke-ui is deliberately absent: it drives the live configuration, so it
// must never run beside a live instance.
const juce::StringArray& isolatedModes() {
    static const juce::StringArray modes {"--self-test", "--ui-test", "--system-eq-test", "--system-eq-status", "--screenshot",
        "--desktop-smoke", "--meter-smoke", "--backend-download", "--compare-recordings", "--verify-backend", "--disable-system-eq"};
    return modes;
}
class App : public juce::JUCEApplication, private juce::Timer {
public:
    const juce::String getApplicationName() override { return "Soundee"; }
    const juce::String getApplicationVersion() override { return JUCE_APPLICATION_VERSION_STRING; }
    bool moreThanOneInstanceAllowed() override {
        // Regular desktop launches share one instance and one diagnostic writer.
        // QA processes use independent folders and may run alongside the app.
        const auto parameters = juce::StringArray::fromTokens(getCommandLineParameters(), true);
        const auto first = parameters.isEmpty() ? juce::String() : parameters[0];
        return isolatedModes().contains(first.unquoted());
    }
    void initialise(const juce::String& command) override {
        auto args = juce::StringArray::fromTokens(command, true); args.removeEmptyStrings();
        for (auto& arg : args) arg = arg.unquoted();
        if (args.size() == 1 && args[0] == "--disable-system-eq") {
            // Used by the uninstaller: remove Soundee's include from config.txt so
            // no correction keeps running once the app is gone. Profiles, backups
            // and active.txt are preserved.
            const auto result = SystemEq::disable(SystemEq::configDirectory());
            if (result.failed()) std::fprintf(stderr, "Soundee: %s\n", result.getErrorMessage().toRawUTF8());
            setApplicationReturnValue(result.wasOk() ? 0 : 1); quit(); return;
        }
        if (args.size() >= 3 && args[0] == "--verify-backend") {
            const auto folder = juce::File(args[2]); folder.createDirectory();
            try {
                MainComponent component(true, folder.getChildFile("verification-logs"));
                const auto report = component.runBackendVerificationChecks(juce::File(args[1]), folder);
                folder.getChildFile("backend-result.json").replaceWithText(juce::JSON::toString(report)); setApplicationReturnValue(static_cast<bool>(report["passed"]) ? 0 : 1);
            } catch (const std::exception& error) { folder.getChildFile("backend-result.json").replaceWithText(juce::JSON::toString(fields({{"passed", false}, {"reason", error.what()}}))); setApplicationReturnValue(1); }
            quit(); return;
        }
        if (args.size() >= 2 && args[0] == "--desktop-smoke") {
            const auto folder = juce::File(args[1]); folder.createDirectory();
            window = std::make_unique<Window>(folder.getChildFile("desktop-logs"), true, true); createTray();
            auto notifications = std::make_shared<EndpointNotifications>();
            const auto startup = StartupRegistration::runChecks(folder);
            juce::Timer::callAfterDelay(1000, [this, folder, startup, notifications] {
                runDesktopChecks(folder, startup, notifications->registered());
            }); return;
        }
        if (args.size() >= 4 && args[0] == "--compare-recordings") {
            ComparisonReport report; const auto result = ResponseComparison::analyze(juce::File(args[1]), juce::File(args[2]), report);
            setApplicationReturnValue(result.wasOk() && report.writeCsv(juce::File(args[3])).wasOk() ? 0 : 1); quit(); return;
        }
        if (args.size() >= 2 && args[0] == "--meter-smoke") {
            const auto folder = juce::File(args[1]); folder.createDirectory();
            meterLogs = std::make_unique<Diagnostics>(folder.getChildFile("meter-logs"));
            meter = std::make_unique<SystemAudioMeter>(*meterLogs);
            juce::String id = args.size() >= 3 ? args[2] : juce::String();
            if (args.size() < 3) for (const auto& output : SystemEq::outputs()) if (output.isDefault) { id = output.id; break; }
            meter->selectEndpoint(id);
            juce::Timer::callAfterDelay(2500, [this, folder, id] {
                const auto reading = meter->levels.consume(); const bool connected = meter->online.load();
                folder.getChildFile("meter-result.json").replaceWithText(juce::JSON::toString(fields({
                    {"passed", connected}, {"endpoint_id", id}, {"mode", "wasapi_loopback"},
                    {"sample_rate", meter->sampleRate.load()}, {"received_samples", reading.updatedAt != 0},
                    {"left_peak", reading.peak[0]}, {"right_peak", reading.peak[1]},
                    {"left_clipped", reading.clipped[0]}, {"right_clipped", reading.clipped[1]}})));
                setApplicationReturnValue(connected ? 0 : 1); quit();
            });
            return;
        }
        if (args.size() >= 2 && args[0] == "--backend-download") {
            auto folder = juce::File(args[1]); folder.createDirectory();
            BackendDownload download(folder.getChildFile("EqualizerAPO-x64-1.4.2.exe")); download.run();
            folder.getChildFile("backend-download-result.json").replaceWithText(juce::JSON::toString(fields({
                {"passed", download.success}, {"sha256_verified", BackendDownload::verified(download.file)}, {"error", download.error}})));
            setApplicationReturnValue(download.success ? 0 : 1); quit(); return;
        }
        if (args.size() >= 2 && args[0] == "--system-eq-status") {
            juce::Array<juce::var> outputs;
            for (const auto& output : SystemEq::outputs()) outputs.add(fields({{"id", output.id}, {"guid", output.guid},
                {"name", output.name}, {"apo_installed", output.apoInstalled}, {"effects_disabled", output.effectsDisabled},
                {"pre_mix_installed", output.preMixInstalled}, {"post_mix_installed", output.postMixInstalled},
                {"preferred_stage", SystemEq::stageName(output.preferredStage())}, {"is_default", output.isDefault}}));
            const auto state = SystemEq::state(SystemEq::configDirectory());
            const auto report = fields({{"outputs", outputs}, {"backend_installed", SystemEq::installDirectory().exists()},
                {"configured", state.configured}, {"endpoint_guid", state.endpointGuid},
                {"configured_stage", SystemEq::stageName(state.stage)}});
            juce::File(args[1]).replaceWithText(juce::JSON::toString(report)); quit(); return;
        }
        if (args.size() >= 3 && args[0] == "--system-eq-test") {
            auto folder = juce::File(args[2]); folder.createDirectory();
            try {
                const auto report = SystemEq::runChecks(Profile::load(juce::File(args[1])), folder);
                folder.getChildFile("system-eq-result.json").replaceWithText(juce::JSON::toString(report));
            } catch (const std::exception& error) {
                folder.getChildFile("system-eq-result.json").replaceWithText(juce::JSON::toString(fields({{"passed", false}, {"reason", error.what()}})));
                setApplicationReturnValue(1);
            }
            quit(); return;
        }
        if (args.size() >= 3 && args[0] == "--self-test") {
            setApplicationReturnValue(selfTest(juce::File(args[1]), juce::File(args[2]))); quit(); return;
        }
        if (args.size() >= 2 && args[0] == "--screenshot") {
            MainComponent component(true, juce::File(args[1]).getParentDirectory().getChildFile("screenshot-logs"));
            auto image = component.createComponentSnapshot(component.getLocalBounds(), true, 1.5f);
            auto output = juce::File(args[1]).createOutputStream(); juce::PNGImageFormat png;
            if (output) { output->setPosition(0); output->truncate(); }
            setApplicationReturnValue(output && png.writeImageToStream(image, *output) ? 0 : 1); quit(); return;
        }
        if (args.size() >= 3 && args[0] == "--ui-test") {
            auto folder = juce::File(args[2]); folder.createDirectory();
            try {
                MainComponent component(true, folder.getChildFile("ui-logs"));
                auto report = component.runUiChecks(juce::File(args[1]), folder);
                folder.getChildFile("ui-result.json").replaceWithText(juce::JSON::toString(report));
            } catch (const std::exception& error) {
                folder.getChildFile("ui-result.json").replaceWithText(juce::JSON::toString(fields({{"passed", false}, {"reason", error.what()}})));
                setApplicationReturnValue(1);
            }
            quit(); return;
        }
        // An isolated mode with missing arguments must not fall through to a
        // second, unlocked live instance of the app.
        if (!args.isEmpty() && (isolatedModes().contains(args[0]) || (args[0] == "--smoke-ui" && args.size() < 2))) {
            std::fprintf(stderr, "Soundee: missing arguments for %s\n", args[0].toRawUTF8());
            setApplicationReturnValue(2); quit(); return;
        }
        window = std::make_unique<Window>(args.size() >= 2 && args[0] == "--smoke-ui"
            ? juce::File(args[1]).getChildFile("native-logs") : juce::File(), args.contains("--background"));
        createTray(); startTimerHz(1);
        if (args.size() >= 2 && args[0] == "--smoke-ui") {
            auto folder = juce::File(args[1]); folder.createDirectory();
            juce::Timer::callAfterDelay(2000, [this, folder] {
                auto* component = static_cast<MainComponent*>(window->getContentComponent());
                auto report = component->liveStatus();
                folder.getChildFile("live-result.json").replaceWithText(juce::JSON::toString(report));
                auto image = component->createComponentSnapshot(component->getLocalBounds(), true, 1.5f);
                auto stream = folder.getChildFile("live-interface.png").createOutputStream();
                if (stream) { stream->setPosition(0); stream->truncate(); juce::PNGImageFormat().writeImageToStream(image, *stream); }
                if (!static_cast<bool>(report["profile_loaded"]))
                    setApplicationReturnValue(1);
                quit();
            });
        }
        if (args.size() == 1 && args[0].endsWithIgnoreCase(".swproj"))
            static_cast<MainComponent*>(window->getContentComponent())->loadProfile(juce::File(args[0]));
    }
    void shutdown() override { stopTimer(); tray.reset(); window.reset(); meter.reset(); meterLogs.reset(); }
    void systemRequestedQuit() override {
        // Windows sends WM_QUERYENDSESSION here at sign-out/shutdown and may end
        // the process before the posted quit runs, so persist pending work now.
        if (window) static_cast<MainComponent*>(window->getContentComponent())->prepareForShutdown();
        quit();
    }
    void anotherInstanceStarted(const juce::String& command) override {
        if (!window) return;
        auto args = juce::StringArray::fromTokens(command, true); args.removeEmptyStrings();
        if (args.size() == 1 && args[0].unquoted().endsWithIgnoreCase(".swproj"))
            static_cast<MainComponent*>(window->getContentComponent())->loadProfile(juce::File(args[0].unquoted()));
        if (!args.contains("--background")) showWindow();
    }
private:
    class Window : public juce::DocumentWindow {
    public:
        explicit Window(juce::File diagnosticDirectory = {}, bool hidden = false, bool headless = false)
            : DocumentWindow("Soundee", juce::Colour(0xff070907), allButtons) {
            setUsingNativeTitleBar(true); setContentOwned(new MainComponent(headless, diagnosticDirectory), true);
            setResizable(true, false); setResizeLimits(1180, 760, 2200, 1400);
            centreWithSize(getWidth(), getHeight()); setVisible(!hidden);
        }
        void closeButtonPressed() override {
            if (hideToTray("Window closed to tray; profile following continues")) return;
            juce::JUCEApplication::getInstance()->systemRequestedQuit();
        }
        void minimiseButtonPressed() override {
            if (!hideToTray("Window minimized to tray; profile following continues")) DocumentWindow::minimiseButtonPressed();
        }
        void minimisationStateChanged(bool minimised) override {
            // Native Windows titlebar buttons bypass minimiseButtonPressed().
            if (minimised) hideToTray("Window minimized to tray; profile following continues");
        }
    private:
        bool hideToTray(const juce::String& message) {
            auto* component = static_cast<MainComponent*>(getContentComponent());
            if (!component || !component->closesToTray()) return false;
            setVisible(false); component->recordDesktopEvent("desktop.window.hidden", message); return true;
        }
    };
    class Tray : public juce::SystemTrayIconComponent {
    public:
        explicit Tray(App& application) : app(application) {
            const auto icon = juce::ImageCache::getFromMemory(BinaryData::soundee_png, BinaryData::soundee_pngSize).rescaled(32, 32);
            setIconImage(icon, icon); setIconTooltip("Soundee");
        }
        void mouseDown(const juce::MouseEvent& event) override {
            // Windows tray mouse-up events have already lost their button flags.
            if (event.mods.isPopupMenu()) showMenu();
            else if (event.mods.isLeftButtonDown() && app.window) {
                auto* component = static_cast<MainComponent*>(app.window->getContentComponent());
                if (!component->traySwitchEnabled()) app.showWindow();
                else if (const auto result = component->cycleTrayProfile(); result.failed()) {
                    // Show the reason beside the window rather than as a lone dialog.
                    app.showWindow(); component->showError(result.getErrorMessage());
                }
                setIconTooltip(component->trayDescription());
            }
        }
        void showProfileNotification(const juce::String& profileName, const juce::String& outputName) {
            showInfoBubble("Soundee profile changed", profileName.substring(0, 150)
                + (outputName.isNotEmpty() ? "\n" + outputName.substring(0, 100) : juce::String()));
            if (app.window) static_cast<MainComponent*>(app.window->getContentComponent())->recordDesktopEvent(
                "desktop.profile.notification", "Automatic profile change notification requested");
        }
    private:
        juce::Rectangle<int> menuAnchor() const {
#if JUCE_WINDOWS
            const auto toScreenArea = [](juce::Rectangle<int> physicalArea) {
                const auto& desktop = juce::Desktop::getInstance();
                return (desktop.getDisplays().physicalToLogical(physicalArea).toFloat()
                    / desktop.getGlobalScaleFactor()).toNearestInt();
            };
            // Tray callbacks have no usable MouseEvent coordinates. Ask Explorer
            // for the icon itself, including when it is in the overflow panel.
            if (const auto* icon = static_cast<const NOTIFYICONDATAW*>(getNativeHandle())) {
                NOTIFYICONIDENTIFIER identifier {};
                identifier.cbSize = sizeof(identifier); identifier.hWnd = icon->hWnd; identifier.uID = icon->uID;
                RECT bounds {};
                if (SUCCEEDED(Shell_NotifyIconGetRect(&identifier, &bounds)) && bounds.right > bounds.left && bounds.bottom > bounds.top)
                    return toScreenArea(juce::Rectangle<int>::leftTopRightBottom(bounds.left, bounds.top, bounds.right, bounds.bottom));
            }
            // Explorer can briefly be unavailable while restarting. Use the
            // native cursor position as a fallback in the same coordinate space.
            POINT cursor {};
            if (GetPhysicalCursorPos(&cursor)) return toScreenArea({cursor.x, cursor.y, 1, 1});
#endif
            return {juce::Desktop::getMousePosition(), {1, 1}};
        }
        void showMenu() {
            juce::PopupMenu menu; menu.addItem(1, "Open Soundee"); menu.addItem(2, "Toggle EQ bypass");
            menu.addItem(5, "Tray profile switching...");
            menu.addItem(3, "Start with Windows", true, StartupRegistration::enabled()); menu.addSeparator(); menu.addItem(4, "Exit Soundee");
            auto safe = juce::Component::SafePointer<Tray>(this);
            menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(this).withTargetScreenArea(menuAnchor())
                .withPreferredPopupDirection(juce::PopupMenu::Options::PopupDirection::upwards), [safe](int item) {
                if (!safe) return; auto& app = safe->app;
                if (item == 1) app.showWindow();
                if (item == 2 && app.window) static_cast<MainComponent*>(app.window->getContentComponent())->toggleBypass();
                if (item == 5 && app.window) { app.showWindow(); static_cast<MainComponent*>(app.window->getContentComponent())->showTraySettings(); }
                if (item == 3) {
                    const auto result = StartupRegistration::setEnabled(!StartupRegistration::enabled());
                    if (result.failed()) juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "Soundee", result.getErrorMessage());
                    else if (app.window) static_cast<MainComponent*>(app.window->getContentComponent())->recordDesktopEvent("desktop.startup.changed", "Windows startup setting updated");
                }
                if (item == 4) app.quit();
            });
        }
        App& app;
    };
    void createTray() {
        tray = std::make_unique<Tray>(*this);
        if (window) static_cast<MainComponent*>(window->getContentComponent())->onAutomaticProfileChanged =
            [safe = juce::Component::SafePointer<Tray>(tray.get())](const juce::String& profileName, const juce::String& outputName) {
                if (safe) safe->showProfileNotification(profileName, outputName);
            };
    }
    void runDesktopChecks(const juce::File& folder, const juce::var& startup, bool endpointsRegistered) {
        auto report = fields({{"passed", false}, {"endpoint_notifications_registered", endpointsRegistered},
            {"startup_test", startup}, {"live_eq_preserved", true}});
        try {
            require(tray && tray->getNativeHandle(), "Native tray icon missing");
            report.getDynamicObject()->setProperty("native_tray_handle", true);
#if JUCE_WINDOWS
            // Use the same native callback messages as Explorer. In particular,
            // JUCE removes all mouse-button modifiers from WM_RBUTTONUP.
            const auto* icon = static_cast<const NOTIFYICONDATAW*>(tray->getNativeHandle());
            const auto click = [&](UINT button) { SendMessageW(icon->hWnd, icon->uCallbackMessage, icon->uID, button); };
            const auto minimise = [&] { SendMessageW(static_cast<HWND>(window->getWindowHandle()), WM_SYSCOMMAND, SC_MINIMIZE, 0); };
            auto* component = static_cast<MainComponent*>(window->getContentComponent());
            showWindow(); minimise();
            require(!window->isVisible(), "Native Minimize did not hide to tray");
            report.getDynamicObject()->setProperty("native_minimize_hides_window", true);
            click(WM_LBUTTONDOWN); click(WM_LBUTTONUP);
            require(window->isVisible() && !window->isMinimised(), "Tray left-click did not restore a minimized window");
            report.getDynamicObject()->setProperty("tray_click_restores_window", true);
            window->closeButtonPressed(); require(!window->isVisible(), "Close did not hide to tray");
            report.getDynamicObject()->setProperty("close_hides_window", true);
            click(WM_RBUTTONDOWN); click(WM_RBUTTONUP);
            require(juce::Component::getCurrentlyModalComponent() && !window->isVisible(), "Tray right-click did not open its menu without reopening the window");
            report.getDynamicObject()->setProperty("native_tray_right_click_menu", true);
            NOTIFYICONIDENTIFIER identifier {};
            identifier.cbSize = sizeof(identifier); identifier.hWnd = icon->hWnd; identifier.uID = icon->uID;
            RECT nativeIconBounds {};
            require(SUCCEEDED(Shell_NotifyIconGetRect(&identifier, &nativeIconBounds)), "Could not locate the native tray icon");
            const auto& desktop = juce::Desktop::getInstance();
            const auto iconBounds = (desktop.getDisplays().physicalToLogical(juce::Rectangle<int>::leftTopRightBottom(
                nativeIconBounds.left, nativeIconBounds.top, nativeIconBounds.right, nativeIconBounds.bottom)).toFloat()
                / desktop.getGlobalScaleFactor()).toNearestInt();
            const auto menuBounds = juce::Component::getCurrentlyModalComponent()->getScreenBounds();
            report.getDynamicObject()->setProperty("tray_icon_bounds", iconBounds.toString());
            report.getDynamicObject()->setProperty("tray_menu_bounds", menuBounds.toString());
            require(menuBounds.getX() < iconBounds.getRight() && menuBounds.getRight() > iconBounds.getX(),
                "Tray menu is not horizontally aligned with its icon");
            const auto* display = desktop.getDisplays().getDisplayForRect(iconBounds);
            require(display != nullptr, "Tray icon display missing");
            const auto workArea = (display->userArea.toFloat() / desktop.getGlobalScaleFactor()).toNearestInt();
            require(workArea.contains(menuBounds), "Tray menu extends outside the display work area");
            if (iconBounds.getY() - workArea.getY() > menuBounds.getHeight() + 30) {
                require(menuBounds.getBottom() <= iconBounds.getY() && iconBounds.getY() - menuBounds.getBottom() < 32,
                    "Tray menu is not immediately above its icon");
            } else {
                require(std::abs(menuBounds.getY() - iconBounds.getBottom()) < 32,
                    "Tray menu is not adjacent to its icon");
            }
            report.getDynamicObject()->setProperty("tray_menu_anchored_to_icon", true);
            juce::PopupMenu::dismissAllActiveMenus();
            component->setCloseToTray(false); showWindow(); minimise();
            require(window->isVisible() && window->isMinimised(), "Tray option off did not preserve taskbar minimization");
            report.getDynamicObject()->setProperty("tray_disabled_minimizes_to_taskbar", true);
            showWindow(); require(window->isVisible() && !window->isMinimised(), "Reopening did not clear taskbar minimization");
            component->setCloseToTray(true); window->minimiseButtonPressed();
            require(!window->isVisible(), "Minimize callback did not hide to tray");
            report.getDynamicObject()->setProperty("minimize_callback_hides_window", true);
#endif
            require(static_cast<bool>(startup["passed"]), "Startup registration regression");
            report.getDynamicObject()->setProperty("passed", true);
        } catch (const std::exception& error) { report.getDynamicObject()->setProperty("reason", error.what()); }
        folder.getChildFile("desktop-result.json").replaceWithText(juce::JSON::toString(report));
        setApplicationReturnValue(static_cast<bool>(report["passed"]) ? 0 : 1); quit();
    }
    void showWindow() { if (window) { window->setMinimised(false); window->setVisible(true); window->toFront(true); static_cast<MainComponent*>(window->getContentComponent())->recordDesktopEvent("desktop.window.shown", "Window reopened"); } }
    void timerCallback() override { if (tray && window) tray->setIconTooltip(static_cast<MainComponent*>(window->getContentComponent())->trayDescription()); }
    std::unique_ptr<Window> window;
    std::unique_ptr<Tray> tray;
    std::unique_ptr<Diagnostics> meterLogs;
    std::unique_ptr<SystemAudioMeter> meter;
};
}
START_JUCE_APPLICATION(soundee::App)
