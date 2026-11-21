#include "OutputSwitch.h"
#include "Diagnostics.h"
#define NOMINMAX
#include <windows.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <audioclient.h>
#include <wrl/client.h>
#include <array>
#include <cmath>
#include <map>
#include <stdexcept>

namespace soundee {
namespace {
// Windows' desktop policy COM interface is absent from the public SDK. Keep
// its ABI isolated here. Method order/IDs can be cross-checked against
// https://github.com/LizardByte/Sunshine/blob/master/src/platform/windows/PolicyConfig.h
struct __declspec(uuid("f8679f50-850a-41cf-9c72-430f290290c8")) DesktopAudioPolicy : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX*, WAVEFORMATEX*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, INT64*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR, ERole) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};
const CLSID policyClass = {0x870af99c, 0x171d, 0x4f9e, {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};
struct Volume { float level = 0; bool muted = false; };
struct Backend {
    virtual ~Backend() = default;
    virtual juce::Result defaultOutput(int role, juce::String&) = 0;
    virtual juce::Result readVolume(const juce::String&, Volume&) = 0;
    virtual juce::Result writeVolume(const juce::String&, Volume) = 0;
    virtual juce::Result setDefault(const juce::String&, int role) = 0;
};
juce::Result checked(HRESULT hr, const juce::String& action) {
    return SUCCEEDED(hr) ? juce::Result::ok() : juce::Result::fail(action + " (Windows error 0x" + juce::String::toHexString(static_cast<unsigned int>(hr)) + ").");
}
struct WindowsBackend final : Backend {
    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator;
    Microsoft::WRL::ComPtr<DesktopAudioPolicy> policy;
    bool comOwned = false;
    juce::Result ready = juce::Result::ok();
    WindowsBackend() {
        const auto hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED); comOwned = SUCCEEDED(hr);
        if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) { ready = checked(hr, "Unable to initialize Windows audio"); return; }
        ready = checked(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(enumerator.GetAddressOf())), "Unable to access Windows outputs");
        if (ready.wasOk()) ready = checked(CoCreateInstance(policyClass, nullptr, CLSCTX_ALL, IID_PPV_ARGS(policy.GetAddressOf())), "Windows output switching is unavailable");
    }
    ~WindowsBackend() { policy.Reset(); enumerator.Reset(); if (comOwned) CoUninitialize(); }
    juce::Result defaultOutput(int role, juce::String& id) override {
        if (ready.failed()) return ready;
        Microsoft::WRL::ComPtr<IMMDevice> device;
        auto hr = enumerator->GetDefaultAudioEndpoint(eRender, static_cast<ERole>(role), device.GetAddressOf());
        LPWSTR text = nullptr;
        if (SUCCEEDED(hr)) hr = device->GetId(&text);
        if (SUCCEEDED(hr)) id = juce::String(text);
        CoTaskMemFree(text); return checked(hr, "Unable to read the current Windows output");
    }
    juce::Result endpoint(const juce::String& id, Microsoft::WRL::ComPtr<IAudioEndpointVolume>& volume) {
        if (ready.failed()) return ready;
        Microsoft::WRL::ComPtr<IMMDevice> device;
        auto hr = enumerator->GetDevice(id.toWideCharPointer(), device.GetAddressOf());
        DWORD state = 0;
        if (SUCCEEDED(hr)) hr = device->GetState(&state);
        if (SUCCEEDED(hr) && state != DEVICE_STATE_ACTIVE) hr = HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
        if (SUCCEEDED(hr)) hr = device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(volume.GetAddressOf()));
        return checked(hr, "Unable to access this output's Windows volume; check that it is connected");
    }
    juce::Result readVolume(const juce::String& id, Volume& state) override {
        Microsoft::WRL::ComPtr<IAudioEndpointVolume> volume;
        const auto result = endpoint(id, volume); if (result.failed()) return result;
        auto hr = volume->GetMasterVolumeLevelScalar(&state.level); BOOL muted = FALSE;
        if (SUCCEEDED(hr)) hr = volume->GetMute(&muted);
        state.muted = muted != FALSE; return checked(hr, "Unable to read Windows output volume");
    }
    juce::Result writeVolume(const juce::String& id, Volume state) override {
        Microsoft::WRL::ComPtr<IAudioEndpointVolume> volume;
        const auto result = endpoint(id, volume); if (result.failed()) return result;
        auto hr = volume->SetMasterVolumeLevelScalar(state.level, nullptr);
        if (SUCCEEDED(hr)) hr = volume->SetMute(state.muted, nullptr);
        return checked(hr, "Unable to set Windows output volume");
    }
    juce::Result setDefault(const juce::String& id, int role) override {
        if (ready.failed()) return ready;
        return checked(policy->SetDefaultEndpoint(id.toWideCharPointer(), static_cast<ERole>(role)), "Unable to change the Windows default output");
    }
};
juce::Result activateWith(Backend& backend, const juce::String& target, int inactive, int active) {
    if (target.isEmpty() || inactive < OutputSwitch::keepVolume || inactive > 100 || active < 0 || active > 100)
        return juce::Result::fail("Select a linked output and volumes between 0% and 100%.");
    std::array<juce::String, 3> defaults;
    for (int role = 0; role < 3; ++role) { const auto result = backend.defaultOutput(role, defaults[role]); if (result.failed()) return result; }
    const auto previous = defaults[eMultimedia];
    // Keep a separately chosen communications device (e.g. a call headset);
    // only move that role when it was following the main output.
    std::array<bool, 3> switchRole {true, true, defaults[eCommunications].equalsIgnoreCase(previous)};
    Volume incoming, outgoing;
    auto result = backend.readVolume(target, incoming); if (result.failed()) return result;
    const bool different = !target.equalsIgnoreCase(previous), changeOutgoing = different && inactive != OutputSwitch::keepVolume;
    if (changeOutgoing) { result = backend.readVolume(previous, outgoing); if (result.failed()) return result; }
    bool incomingTouched = false, outgoingTouched = false;
    std::array<bool, 3> defaultsTouched {};
    const auto rollback = [&](const juce::Result& failure) {
        bool restored = true;
        for (int role = 0; role < 3; ++role) if (defaultsTouched[role]) restored &= backend.setDefault(defaults[role], role).wasOk();
        if (incomingTouched) restored &= backend.writeVolume(target, incoming).wasOk();
        if (outgoingTouched) restored &= backend.writeVolume(previous, outgoing).wasOk();
        for (int role = 0; role < 3; ++role) if (defaultsTouched[role]) {
            juce::String actual;
            restored &= backend.defaultOutput(role, actual).wasOk() && actual.equalsIgnoreCase(defaults[role]);
        }
        const auto volumeRestored = [&](const juce::String& id, Volume expected) {
            Volume actual;
            return backend.readVolume(id, actual).wasOk() && std::abs(actual.level - expected.level) < .005f && actual.muted == expected.muted;
        };
        if (incomingTouched) restored &= volumeRestored(target, incoming);
        if (outgoingTouched) restored &= volumeRestored(previous, outgoing);
        return juce::Result::fail(failure.getErrorMessage() + (restored ? " Previous audio settings restored."
            : " Some previous audio settings could not be restored. Check Windows Sound settings."));
    };
    // Set the destination volume before routing audio to it, so an old, louder
    // saved Windows volume cannot briefly play when the default changes.
    if (changeOutgoing) { outgoingTouched = true; result = backend.writeVolume(previous, {inactive / 100.f, inactive == 0}); if (result.failed()) return rollback(result); }
    incomingTouched = true;
    result = backend.writeVolume(target, {active / 100.f, active == 0}); if (result.failed()) return rollback(result);
    for (int role = 0; role < 3; ++role) if (switchRole[role]) { defaultsTouched[role] = true; result = backend.setDefault(target, role); if (result.failed()) return rollback(result); }
    for (int role = 0; role < 3; ++role) if (switchRole[role]) {
        juce::String actual; result = backend.defaultOutput(role, actual);
        if (result.failed()) return rollback(result);
        if (!actual.equalsIgnoreCase(target)) return rollback(juce::Result::fail("Windows did not retain the requested default output."));
    }
    return juce::Result::ok();
}
}
juce::Result OutputSwitch::activate(const juce::String& id, int inactive, int active) {
    WindowsBackend backend; if (backend.ready.failed()) return backend.ready;
    return activateWith(backend, id, inactive, active);
}
juce::var OutputSwitch::runChecks() {
    struct Simulated final : Backend {
        std::array<juce::String, 3> defaults {"speakers", "speakers", "calls"};
        std::map<juce::String, Volume> volumes {{"speakers", {.7f, false}}, {"headphones", {.9f, true}}, {"calls", {.4f, false}}};
        int operation = 0, failAt = -1; bool ignoreDefault = false, ignoreRestore = false;
        juce::StringArray writes;
        juce::Result step() { return ++operation == failAt ? juce::Result::fail("Simulated Windows failure") : juce::Result::ok(); }
        juce::Result defaultOutput(int role, juce::String& id) override { const auto r = step(); if (r.wasOk()) id = defaults[role]; return r; }
        juce::Result readVolume(const juce::String& id, Volume& state) override { const auto r = step(); if (r.failed()) return r; if (!volumes.count(id)) return juce::Result::fail("Disconnected"); state = volumes.at(id); return r; }
        juce::Result writeVolume(const juce::String& id, Volume state) override { writes.add(id); volumes[id] = state; return step(); }
        juce::Result setDefault(const juce::String& id, int role) override {
            if (!ignoreDefault && !(ignoreRestore && operation >= failAt)) defaults[role] = id;
            return step();
        }
    };
    const auto require = [](bool value, const char* reason) { if (!value) throw std::runtime_error(reason); };
    Simulated normal;
    require(activateWith(normal, "headphones", 0, 30).wasOk(), "Output switch failed");
    require(normal.defaults == std::array<juce::String, 3>{"headphones", "headphones", "calls"}
        && normal.volumes["speakers"].level == 0 && normal.volumes["speakers"].muted
        && normal.volumes["headphones"].level == .3f && !normal.volumes["headphones"].muted, "Output switch lost volumes, unmute or a default role");
    const auto operations = normal.operation;
    for (int fail = 1; fail <= operations; ++fail) {
        Simulated broken; const auto before = broken; broken.failAt = fail;
        require(activateWith(broken, "headphones", 5, 42).failed(), "Injected output-switch failure was ignored");
        require(broken.defaults == before.defaults, "Partial failure lost original default outputs");
        for (const auto& [id, volume] : before.volumes) require(broken.volumes[id].level == volume.level
            && broken.volumes[id].muted == volume.muted, "Partial failure lost original volume/mute state");
    }
    Simulated custom; require(activateWith(custom, "headphones", 12, 47).wasOk()
        && custom.volumes["speakers"].level == .12f && custom.volumes["headphones"].level == .47f, "Custom volumes ignored");
    Simulated same; require(activateWith(same, "speakers", 0, 22).wasOk() && same.volumes["speakers"].level == .22f, "Profiles sharing an output muted the active device");
    Simulated missing; require(activateWith(missing, "missing", 0, 30).failed() && missing.volumes.size() == 3, "Disconnected output was accepted");
    Simulated invalid; require(activateWith(invalid, "headphones", -2, 30).failed() && invalid.operation == 0, "Invalid volume changed Windows state");
    Simulated keep; require(activateWith(keep, "headphones", OutputSwitch::keepVolume, 30).wasOk() && !keep.writes.contains("speakers")
        && keep.volumes["speakers"].level == .7f && !keep.volumes["speakers"].muted, "An output without a profile had its volume changed");
    Simulated following; following.defaults = {"speakers", "speakers", "speakers"};
    require(activateWith(following, "headphones", 0, 30).wasOk() && following.defaults[eCommunications] == "headphones",
        "Communications role did not follow the main output");
    Simulated ignored; ignored.ignoreDefault = true;
    require(activateWith(ignored, "headphones", 0, 30).failed() && ignored.volumes["speakers"].level == .7f
        && ignored.volumes["headphones"].muted, "Unconfirmed Windows default did not restore volumes");
    Simulated untouched; untouched.failAt = 6;
    require(activateWith(untouched, "headphones", 0, 30).failed() && !untouched.writes.contains("headphones"),
        "Rollback wrote to a destination that had never been changed");
    Simulated refusedRestore; refusedRestore.failAt = 8; refusedRestore.ignoreRestore = true;
    const auto failedRestore = activateWith(refusedRestore, "headphones", 0, 30);
    require(failedRestore.failed() && failedRestore.getErrorMessage().contains("could not be restored"),
        "Rollback claimed success when Windows did not restore a default output");
    WindowsBackend native; juce::String current; Volume volume;
    const auto nativeRead = native.defaultOutput(eMultimedia, current);
    const bool readable = nativeRead.wasOk() && native.readVolume(current, volume).wasOk();
    return fields({{"passed", true}, {"failure_points_checked", operations}, {"live_audio_preserved", true},
        {"windows_policy_available", native.ready.wasOk()}, {"windows_volume_readable", readable},
        {"rollback_confirmed_by_readback", true}, {"untouched_outputs_not_rewritten", true}});
}
}
