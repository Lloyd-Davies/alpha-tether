#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cwctype>
#include <exception>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "CameraRemote_SDK.h"
#include "CrCommandData.h"
#include "CrError.h"
#include "IDeviceCallback.h"

using namespace std::chrono_literals;

namespace {

std::string to_utf8(const std::wstring& value) {
    if (value.empty()) return {};
    int size = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    std::string out(size, '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), out.data(), size, nullptr, nullptr);
    return out;
}

std::wstring from_utf8(const std::string& value) {
    if (value.empty()) return {};
    int size = MultiByteToWideChar(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), nullptr, 0);
    std::wstring out(size, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), out.data(), size);
    return out;
}

std::string json_escape(const std::string& value) {
    std::string out;
    out.reserve(value.size() + 8);
    for (char ch : value) {
        switch (ch) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default: out += ch; break;
        }
    }
    return out;
}

std::string json_string(const std::string& value) {
    return "\"" + json_escape(value) + "\"";
}

std::string hex_error(CrInt32u error) {
    std::ostringstream stream;
    stream << "0x" << std::hex << error;
    return stream.str();
}

void log_stderr(const std::string& message) {
    std::cerr << message << std::endl;
}

std::vector<std::string> split_command(const std::string& line) {
    std::vector<std::string> parts;
    std::stringstream stream(line);
    std::string item;
    while (std::getline(stream, item, '\t')) {
        parts.push_back(item);
    }
    return parts;
}

std::wstring lowercase_ext(const std::wstring& path) {
    std::wstring ext = std::filesystem::path(path).extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
    return ext;
}

bool is_preview_file(const std::wstring& path) {
    const auto ext = lowercase_ext(path);
    return ext == L".jpg" || ext == L".jpeg" || ext == L".png" || ext == L".tif" || ext == L".tiff";
}

bool is_raw_file(const std::wstring& path) {
    const auto ext = lowercase_ext(path);
    return ext == L".arw" || ext == L".raw" || ext == L".dng";
}

bool has_raw_file(const std::vector<std::wstring>& files) {
    return std::any_of(files.begin(), files.end(), [](const auto& path) { return is_raw_file(path); });
}

bool has_preview_file(const std::vector<std::wstring>& files) {
    return std::any_of(files.begin(), files.end(), [](const auto& path) { return is_preview_file(path); });
}

struct CaptureSlot {
    std::mutex mtx;
    std::promise<void>* done_promise = nullptr;
    bool active = false;
    std::vector<std::wstring> files;
    std::wstring postview_filename;
    uint32_t postview_size = 0;
    std::string error;

    void arm(std::promise<void>* promise) {
        std::lock_guard<std::mutex> lock(mtx);
        done_promise = promise;
        active = true;
        files.clear();
        postview_filename.clear();
        postview_size = 0;
        error.clear();
    }

    void add_file(const std::wstring& path) {
        std::lock_guard<std::mutex> lock(mtx);
        files.push_back(path);
        if (done_promise) {
            try { done_promise->set_value(); } catch (...) {}
            done_promise = nullptr;
        }
    }

    void fail(const std::string& message) {
        std::lock_guard<std::mutex> lock(mtx);
        error = message;
        if (done_promise) {
            try { done_promise->set_value(); } catch (...) {}
            done_promise = nullptr;
        }
    }

    void set_postview(const std::wstring& filename, uint32_t size) {
        std::lock_guard<std::mutex> lock(mtx);
        postview_filename = filename;
        postview_size = size;
        if (done_promise) {
            try { done_promise->set_value(); } catch (...) {}
            done_promise = nullptr;
        }
    }

    struct Result {
        std::vector<std::wstring> files;
        std::wstring postview_filename;
        uint32_t postview_size = 0;
        std::string error;
    };

    Result finish() {
        std::lock_guard<std::mutex> lock(mtx);
        active = false;
        done_promise = nullptr;
        return {files, postview_filename, postview_size, error};
    }

    Result snapshot() {
        std::lock_guard<std::mutex> lock(mtx);
        return {files, postview_filename, postview_size, error};
    }
};

struct DeviceSlot {
    std::mutex connect_mutex;
    std::promise<CrInt32u>* connect_promise = nullptr;
    SCRSDK::CrDeviceHandle sdk_handle = 0;
    bool connected = false;
    std::string state = "discovered";
    std::string last_error;
    std::string model;
    std::string serial;
    std::string iface = "USB";
    std::wstring save_dir;
    CaptureSlot capture;

    void arm_connect(std::promise<CrInt32u>* promise) {
        std::lock_guard<std::mutex> lock(connect_mutex);
        connect_promise = promise;
    }

    void clear_connect_waiter() {
        std::lock_guard<std::mutex> lock(connect_mutex);
        connect_promise = nullptr;
    }

    void finish_connect(CrInt32u error) {
        std::lock_guard<std::mutex> lock(connect_mutex);
        if (connect_promise) {
            try { connect_promise->set_value(error); } catch (...) {}
            connect_promise = nullptr;
        }
    }
};

struct CameraInfo {
    int index = -1;
    std::string model;
    std::string serial;
    std::string iface;
};

constexpr int MAX_SLOTS = 8;
DeviceSlot g_slots[MAX_SLOTS];
SCRSDK::ICrEnumCameraObjectInfo* g_enum_info = nullptr;
std::vector<std::unique_ptr<SCRSDK::IDeviceCallback>> g_callbacks(MAX_SLOTS);

std::pair<std::string, bool> classify_connect_error(CrInt32u error) {
    if (error == SCRSDK::CrError_Connect_SessionAlreadyOpened) return {"not_ready", true};
    if (error == SCRSDK::CrError_Connect_FailBusy) return {"busy", true};
    if (error == SCRSDK::CrError_Connect_FailRejected) return {"not_ready", true};
    if (error == SCRSDK::CrError_Connect_TimeOut || error == SCRSDK::CrError_Reconnect_TimeOut) return {"error", true};
    if (error == SCRSDK::CrError_Connect_Disconnected) return {"error", true};
    return {"error", false};
}

std::string describe_connect_error(CrInt32u error) {
    if (error == 0) return {};
    if (error == SCRSDK::CrError_Connect_SessionAlreadyOpened) return "camera not ready";
    if (error == SCRSDK::CrError_Connect_FailBusy) return "camera busy";
    if (error == SCRSDK::CrError_Connect_FailRejected) return "connection rejected";
    if (error == SCRSDK::CrError_Connect_TimeOut || error == SCRSDK::CrError_Reconnect_TimeOut) return "connection timed out";
    if (error == SCRSDK::CrError_Connect_Disconnected) return "camera disconnected";
    std::ostringstream stream;
    stream << "sony sdk connect error " << hex_error(error);
    return stream.str();
}

std::string describe_command_error(const char* stage, CrInt32u error) {
    std::ostringstream stream;
    stream << stage << " failed with sony sdk error " << hex_error(error);
    return stream.str();
}

double elapsed_ms(std::chrono::steady_clock::time_point started_at) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started_at).count();
}

struct CaptureTimings {
    double release_down_ms = 0.0;
    double focus_wait_ms = 0.0;
    double release_up_ms = 0.0;
    double event_wait_ms = 0.0;
    double settle_wait_ms = 0.0;
    double preview_wait_ms = 0.0;
    double postview_pull_ms = 0.0;
    double total_ms = 0.0;
    std::string wait_status = "unknown";
    bool saw_preview = false;
    bool saw_raw = false;
    int file_count = 0;
    uint32_t postview_size = 0;
};

std::string capture_timings_to_json(const CaptureTimings& timings) {
    std::ostringstream json;
    json
        << "{"
        << "\"release_down_ms\":" << timings.release_down_ms << ","
        << "\"focus_wait_ms\":" << timings.focus_wait_ms << ","
        << "\"release_up_ms\":" << timings.release_up_ms << ","
        << "\"event_wait_ms\":" << timings.event_wait_ms << ","
        << "\"settle_wait_ms\":" << timings.settle_wait_ms << ","
        << "\"preview_wait_ms\":" << timings.preview_wait_ms << ","
        << "\"postview_pull_ms\":" << timings.postview_pull_ms << ","
        << "\"total_ms\":" << timings.total_ms << ","
        << "\"wait_status\":" << json_string(timings.wait_status) << ","
        << "\"saw_preview\":" << (timings.saw_preview ? "true" : "false") << ","
        << "\"saw_raw\":" << (timings.saw_raw ? "true" : "false") << ","
        << "\"file_count\":" << timings.file_count << ","
        << "\"postview_size\":" << timings.postview_size
        << "}";
    return json.str();
}

class HostCallback : public SCRSDK::IDeviceCallback {
public:
    explicit HostCallback(DeviceSlot* slot) : slot_(slot) {}

    void OnConnected(SCRSDK::DeviceConnectionVersioin) override {
        slot_->connected = true;
        slot_->state = "connected";
        slot_->last_error.clear();
        log_stderr("sony_host OnConnected");
        slot_->finish_connect(0);
    }

    void OnDisconnected(CrInt32u error) override {
        slot_->connected = false;
        slot_->state = "error";
        slot_->last_error = describe_connect_error(error);
        log_stderr("sony_host OnDisconnected error=" + hex_error(error) + " message=" + slot_->last_error);
        slot_->finish_connect(error);
        slot_->capture.fail(slot_->last_error.empty() ? "camera disconnected" : slot_->last_error);
    }

    void OnError(CrInt32u error) override {
        slot_->connected = false;
        const auto classified = classify_connect_error(error);
        slot_->state = classified.first;
        slot_->last_error = describe_connect_error(error);
        log_stderr("sony_host OnError error=" + hex_error(error) + " state=" + slot_->state + " message=" + slot_->last_error);
        slot_->finish_connect(error);
        slot_->capture.fail(slot_->last_error.empty() ? "sdk error" : slot_->last_error);
    }

    void OnCompleteDownload(CrChar* filename, CrInt32u type) override {
        if (filename) {
            log_stderr(
                "sony_host OnCompleteDownload type=" + std::to_string(type) +
                " file=" + to_utf8(std::wstring(filename))
            );
            slot_->capture.add_file(std::wstring(filename));
        }
    }

    void OnNotifyPostViewImage(CrChar* filename, CrInt32u size) override {
        if (filename) {
            log_stderr(
                "sony_host OnNotifyPostViewImage file=" + to_utf8(std::wstring(filename)) +
                " size=" + std::to_string(size)
            );
            slot_->capture.set_postview(std::wstring(filename), size);
        }
    }

    void OnNotifyContentsTransfer(CrInt32u notify, SCRSDK::CrContentHandle handle, CrChar* filename = 0) override {
        const auto file = filename ? to_utf8(std::wstring(filename)) : std::string{};
        log_stderr(
            "sony_host OnNotifyContentsTransfer notify=" + hex_error(notify) +
            " handle=" + hex_error(static_cast<CrInt32u>(handle)) +
            (file.empty() ? "" : " file=" + file)
        );
    }

    void OnWarning(CrInt32u) override {}
    void OnWarningExt(CrInt32u, CrInt32, CrInt32, CrInt32) override {}
    void OnPropertyChanged() override {}
    void OnPropertyChangedCodes(CrInt32u, CrInt32u*) override {}
    void OnLvPropertyChanged() override {}
    void OnLvPropertyChangedCodes(CrInt32u, CrInt32u*) override {}

private:
    DeviceSlot* slot_;
};

void release_enumeration() {
    if (g_enum_info) {
        g_enum_info->Release();
        g_enum_info = nullptr;
    }
}

std::vector<CameraInfo> enumerate_cameras() {
    release_enumeration();
    std::vector<CameraInfo> cameras;
    if (SCRSDK::EnumCameraObjects(&g_enum_info, 3) != SCRSDK::CrError_None || !g_enum_info) {
        return cameras;
    }
    const auto count = static_cast<int>(g_enum_info->GetCount());
    for (int index = 0; index < count; ++index) {
        auto* info = g_enum_info->GetCameraObjectInfo(static_cast<CrInt32u>(index));
        if (!info) continue;
        CameraInfo camera;
        camera.index = index;
        camera.model = to_utf8(info->GetModel() ? std::wstring(info->GetModel()) : L"");
        camera.serial = to_utf8(info->GetId() ? std::wstring(reinterpret_cast<const wchar_t*>(info->GetId())) : L"");
        camera.iface = to_utf8(info->GetConnectionTypeName() ? std::wstring(info->GetConnectionTypeName()) : L"USB");
        cameras.push_back(camera);
    }
    return cameras;
}

bool ensure_callback(int index) {
    if (index < 0 || index >= MAX_SLOTS) return false;
    if (!g_callbacks[index]) {
        g_callbacks[index] = std::make_unique<HostCallback>(&g_slots[index]);
    }
    return true;
}

bool get_device_property(SCRSDK::CrDeviceHandle handle, CrInt32u code, SCRSDK::CrDeviceProperty& out) {
    std::int32_t count = 0;
    SCRSDK::CrDeviceProperty* properties = nullptr;
    const auto err = SCRSDK::GetSelectDeviceProperties(handle, 1, &code, &properties, &count);
    if (err != SCRSDK::CrError_None || !properties || count < 1) {
        if (properties) {
            SCRSDK::ReleaseDeviceProperties(handle, properties);
        }
        return false;
    }
    out = properties[0];
    SCRSDK::ReleaseDeviceProperties(handle, properties);
    return true;
}

void wait_for_focus_lock_after_release_down(DeviceSlot& slot) {
    if (!slot.connected || !slot.sdk_handle) {
        std::this_thread::sleep_for(35ms);
        return;
    }
    const auto deadline = std::chrono::steady_clock::now() + 2500ms;
    bool observed_focus_state = false;
    while (std::chrono::steady_clock::now() < deadline) {
        SCRSDK::CrDeviceProperty focus_property;
        if (!get_device_property(slot.sdk_handle, SCRSDK::CrDeviceProperty_FocusIndication, focus_property)) {
            break;
        }
        observed_focus_state = true;
        const auto value = focus_property.GetCurrentValue();
        if (value == SCRSDK::CrFocusIndicator_Focused_AF_S || value == SCRSDK::CrFocusIndicator_Focused_AF_C) {
            return;
        }
        std::this_thread::sleep_for(100ms);
    }
    if (!observed_focus_state) {
        std::this_thread::sleep_for(35ms);
    }
}

void configure_store_destination(DeviceSlot& slot) {
    SCRSDK::CrDeviceProperty property;
    if (!get_device_property(slot.sdk_handle, SCRSDK::CrDeviceProperty_StillImageStoreDestination, property)) {
        log_stderr("sony_host StillImageStoreDestination read unavailable");
        return;
    }
    if (!property.IsSetEnableCurrentValue()) {
        log_stderr("sony_host StillImageStoreDestination not writable");
        return;
    }
    const auto original = property.GetCurrentValue();
    for (const auto target : {
            static_cast<CrInt64u>(SCRSDK::CrStillImageStoreDestination_HostPCAndMemoryCard),
            static_cast<CrInt64u>(SCRSDK::CrStillImageStoreDestination_HostPC),
        }) {
        property.SetCurrentValue(target);
        const auto err = SCRSDK::SetDeviceProperty(slot.sdk_handle, &property);
        if (err == SCRSDK::CrError_None) {
            log_stderr(
                "sony_host StillImageStoreDestination set from=" + std::to_string(original) +
                " to=" + std::to_string(target)
            );
            return;
        }
        log_stderr(
            "sony_host StillImageStoreDestination set failed target=" + std::to_string(target) +
            " error=" + hex_error(err)
        );
    }
}

void disconnect_slot(int index) {
    if (index < 0 || index >= MAX_SLOTS) return;
    auto& slot = g_slots[index];
    if (slot.sdk_handle) {
        SCRSDK::Disconnect(slot.sdk_handle);
        SCRSDK::ReleaseDevice(slot.sdk_handle);
        slot.sdk_handle = 0;
    }
    slot.connected = false;
    if (slot.state == "connected") {
        slot.state = "discovered";
    }
}

std::string connect_camera(int index, const std::wstring& save_dir) {
    auto cameras = enumerate_cameras();
    auto found = std::find_if(cameras.begin(), cameras.end(), [index](const CameraInfo& item) { return item.index == index; });
    if (found == cameras.end() || !g_enum_info || index >= MAX_SLOTS) {
        return "camera not found";
    }
    auto& slot = g_slots[index];
    if (slot.connected && slot.sdk_handle) {
        return {};
    }
    slot.model = found->model;
    slot.serial = found->serial;
    slot.iface = found->iface;
    ensure_callback(index);
    for (int attempt = 0; attempt < 5; ++attempt) {
        log_stderr(
            "sony_host connect attempt=" + std::to_string(attempt + 1) +
            " index=" + std::to_string(index) +
            " save_dir=" + to_utf8(save_dir)
        );
        std::promise<CrInt32u> promise;
        auto future = promise.get_future();
        slot.arm_connect(&promise);
        slot.connected = false;
        slot.state = "connecting";
        slot.last_error.clear();
        auto* camera_object = const_cast<SCRSDK::ICrCameraObjectInfo*>(
            g_enum_info->GetCameraObjectInfo(static_cast<CrInt32u>(index)));
        SCRSDK::CrError err = SCRSDK::Connect(
            camera_object,
            g_callbacks[index].get(),
            &slot.sdk_handle,
            SCRSDK::CrSdkControlMode_Remote,
            SCRSDK::CrReconnecting_ON,
            "",
            "",
            "",
            0);
        if (err != SCRSDK::CrError_None) {
            slot.clear_connect_waiter();
            const auto classified = classify_connect_error(err);
            slot.state = classified.first;
            slot.last_error = describe_connect_error(err);
            log_stderr("sony_host Connect returned error=" + hex_error(err) + " state=" + slot.state + " message=" + slot.last_error);
            if (!classified.second || attempt == 4) {
                return slot.last_error;
            }
            std::this_thread::sleep_for(2s);
            continue;
        }
        const auto status = future.wait_for(45s);
        if (status == std::future_status::ready) {
            const auto callback_error = future.get();
            if (callback_error == 0 && slot.connected) {
                const auto save_error = SCRSDK::SetSaveInfo(slot.sdk_handle, const_cast<wchar_t*>(save_dir.c_str()), const_cast<wchar_t*>(L"DSC"), -1);
                if (save_error != SCRSDK::CrError_None) {
                    log_stderr(
                        "sony_host SetSaveInfo unsupported error=" + hex_error(save_error) +
                        " message=" + describe_command_error("SetSaveInfo", save_error)
                    );
                }
                slot.save_dir = save_dir;
                configure_store_destination(slot);
                const auto enable_postview = SCRSDK::SetDeviceSetting(slot.sdk_handle, SCRSDK::Setting_Key_EnablePostView, 1);
                if (enable_postview != SCRSDK::CrError_None) {
                    log_stderr("sony_host EnablePostView unsupported error=" + hex_error(enable_postview));
                } else {
                    const auto postview_type = SCRSDK::SetDeviceSetting(
                        slot.sdk_handle,
                        SCRSDK::Setting_Key_PostViewTransferringType,
                        SCRSDK::CrPostViewTransferring_UserSelect_RAM
                    );
                    if (postview_type != SCRSDK::CrError_None) {
                        log_stderr("sony_host PostViewTransferringType unsupported error=" + hex_error(postview_type));
                    }
                }
                slot.last_error.clear();
                slot.state = "connected";
                log_stderr("sony_host connect ready index=" + std::to_string(index));
                return {};
            }
            const auto classified = classify_connect_error(callback_error);
            slot.state = classified.first;
            slot.last_error = describe_connect_error(callback_error);
            log_stderr("sony_host connect callback error=" + hex_error(callback_error) + " state=" + slot.state + " message=" + slot.last_error);
            disconnect_slot(index);
            if (!classified.second || attempt == 4) {
                return slot.last_error;
            }
            std::this_thread::sleep_for(2s);
            continue;
        }
        slot.clear_connect_waiter();
        slot.state = "error";
        slot.last_error = "connection timed out";
        log_stderr("sony_host connect timeout index=" + std::to_string(index));
        if (slot.connected) {
            disconnect_slot(index);
        } else if (slot.sdk_handle) {
            SCRSDK::ReleaseDevice(slot.sdk_handle);
            slot.sdk_handle = 0;
        }
        if (attempt == 4) {
            return slot.last_error;
        }
        std::this_thread::sleep_for(2s);
    }
    return slot.last_error.empty() ? "connection failed" : slot.last_error;
}

std::string capture_camera(
    int index,
    int timeout_ms,
    std::string& preview_filename,
    std::string& preview_format,
    std::string& raw_filename,
    CaptureTimings& timings
) {
    if (index < 0 || index >= MAX_SLOTS) return "invalid camera index";
    auto& slot = g_slots[index];
    if (!slot.connected || !slot.sdk_handle) {
        slot.state = "not_ready";
        slot.last_error = "camera not connected";
        return slot.last_error;
    }
    const auto capture_started_at = std::chrono::steady_clock::now();
    std::promise<void> promise;
    auto future = promise.get_future();
    slot.capture.arm(&promise);
    log_stderr(
        "sony_host capture start index=" + std::to_string(index) +
        " timeout_ms=" + std::to_string(timeout_ms)
    );
    auto stage_started_at = std::chrono::steady_clock::now();
    auto err = SCRSDK::SendCommand(slot.sdk_handle, SCRSDK::CrCommandId_Release, SCRSDK::CrCommandParam_Down);
    timings.release_down_ms = elapsed_ms(stage_started_at);
    log_stderr(
        "sony_host capture phase=release_down index=" + std::to_string(index) +
        " duration_ms=" + std::to_string(timings.release_down_ms)
    );
    if (err != SCRSDK::CrError_None) {
        slot.last_error = describe_command_error("CrCommandParam_Down", err);
        slot.capture.fail(slot.last_error);
        log_stderr("sony_host capture down error=" + hex_error(err) + " message=" + slot.last_error);
        return slot.last_error;
    }
    stage_started_at = std::chrono::steady_clock::now();
    wait_for_focus_lock_after_release_down(slot);
    timings.focus_wait_ms = elapsed_ms(stage_started_at);
    log_stderr(
        "sony_host capture phase=focus_wait index=" + std::to_string(index) +
        " duration_ms=" + std::to_string(timings.focus_wait_ms)
    );
    stage_started_at = std::chrono::steady_clock::now();
    err = SCRSDK::SendCommand(slot.sdk_handle, SCRSDK::CrCommandId_Release, SCRSDK::CrCommandParam_Up);
    timings.release_up_ms = elapsed_ms(stage_started_at);
    log_stderr(
        "sony_host capture phase=release_up index=" + std::to_string(index) +
        " duration_ms=" + std::to_string(timings.release_up_ms)
    );
    if (err != SCRSDK::CrError_None) {
        slot.last_error = describe_command_error("CrCommandParam_Up", err);
        slot.capture.fail(slot.last_error);
        log_stderr("sony_host capture up error=" + hex_error(err) + " message=" + slot.last_error);
        return slot.last_error;
    }

    stage_started_at = std::chrono::steady_clock::now();
    auto wait_status = future.wait_for(std::chrono::milliseconds(timeout_ms));
    timings.event_wait_ms = elapsed_ms(stage_started_at);
    timings.wait_status = wait_status == std::future_status::ready ? "ready" : "timeout";
    log_stderr(
        "sony_host capture phase=event_wait index=" + std::to_string(index) +
        " duration_ms=" + std::to_string(timings.event_wait_ms) +
        " status=" + timings.wait_status
    );
    if (wait_status != std::future_status::ready) {
        log_stderr("sony_host capture entering settle wait index=" + std::to_string(index));
        const auto grace_deadline = std::chrono::steady_clock::now() + 2s;
        stage_started_at = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() < grace_deadline) {
            const auto snapshot = slot.capture.snapshot();
            if (!snapshot.error.empty() || !snapshot.files.empty() || snapshot.postview_size > 0) {
                wait_status = std::future_status::ready;
                timings.wait_status = "settled";
                break;
            }
            std::this_thread::sleep_for(100ms);
        }
        timings.settle_wait_ms = elapsed_ms(stage_started_at);
        log_stderr(
            "sony_host capture phase=settle_wait index=" + std::to_string(index) +
            " duration_ms=" + std::to_string(timings.settle_wait_ms) +
            " status=" + timings.wait_status
        );
    }
    if (wait_status == std::future_status::ready) {
        const auto preview_deadline = std::chrono::steady_clock::now() + 750ms;
        stage_started_at = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() < preview_deadline) {
            const auto snapshot = slot.capture.snapshot();
            if (!snapshot.error.empty() || snapshot.postview_size > 0 || has_preview_file(snapshot.files) || has_raw_file(snapshot.files)) {
                break;
            }
            std::this_thread::sleep_for(50ms);
        }
        timings.preview_wait_ms = elapsed_ms(stage_started_at);
        log_stderr(
            "sony_host capture phase=preview_wait index=" + std::to_string(index) +
            " duration_ms=" + std::to_string(timings.preview_wait_ms)
        );
    }
    const auto finished = slot.capture.finish();
    const auto& files = finished.files;
    const auto& error = finished.error;
    timings.file_count = static_cast<int>(files.size());
    timings.postview_size = finished.postview_size;
    timings.saw_preview = has_preview_file(files) || finished.postview_size > 0;
    timings.saw_raw = has_raw_file(files);
    log_stderr(
        "sony_host capture finish index=" + std::to_string(index) +
        " wait_status=" + std::string(wait_status == std::future_status::ready ? "ready" : "timeout") +
        " files=" + std::to_string(files.size()) +
        " postview_size=" + std::to_string(finished.postview_size) +
        " error=" + (error.empty() ? "<none>" : error)
    );
    for (const auto& file : files) {
        const auto name = to_utf8(std::filesystem::path(file).filename().wstring());
        if (preview_filename.empty() && is_preview_file(file)) {
            preview_filename = name;
            preview_format = to_utf8(lowercase_ext(file));
            if (!preview_format.empty() && preview_format[0] == '.') {
                preview_format.erase(0, 1);
            }
        } else if (raw_filename.empty() && is_raw_file(file)) {
            raw_filename = name;
        }
    }
    if (!error.empty()) {
        slot.last_error = error;
        timings.total_ms = elapsed_ms(capture_started_at);
        return error;
    }
    if (preview_filename.empty() && finished.postview_size > 0) {
        std::vector<CrInt8u> buffer(finished.postview_size);
        stage_started_at = std::chrono::steady_clock::now();
        const auto pull_error = SCRSDK::PullPostViewImage(slot.sdk_handle, buffer.data(), finished.postview_size);
        timings.postview_pull_ms = elapsed_ms(stage_started_at);
        if (pull_error != SCRSDK::CrError_None) {
            slot.last_error = describe_command_error("PullPostViewImage", pull_error);
            log_stderr("sony_host PullPostViewImage error=" + hex_error(pull_error) + " message=" + slot.last_error);
            timings.total_ms = elapsed_ms(capture_started_at);
            return slot.last_error;
        }
        const std::wstring name = finished.postview_filename.empty() ? L"postview.jpg" : finished.postview_filename;
        const auto output = std::filesystem::path(slot.save_dir) / name;
        std::ofstream file(output, std::ios::out | std::ios::binary);
        if (!file.good()) {
            slot.last_error = "failed to write pulled postview image";
            log_stderr("sony_host postview write error path=" + to_utf8(output.wstring()));
            return slot.last_error;
        }
        file.write(reinterpret_cast<const char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
        file.close();
        preview_filename = to_utf8(output.filename().wstring());
        preview_format = to_utf8(lowercase_ext(output.wstring()));
        if (!preview_format.empty() && preview_format[0] == '.') {
            preview_format.erase(0, 1);
        }
        log_stderr(
            "sony_host capture phase=pull_postview index=" + std::to_string(index) +
            " duration_ms=" + std::to_string(timings.postview_pull_ms) +
            " file=" + preview_filename +
            " size=" + std::to_string(buffer.size())
        );
    }
    if (wait_status != std::future_status::ready) {
        slot.last_error = "capture timed out waiting for downloaded preview";
        timings.total_ms = elapsed_ms(capture_started_at);
        return slot.last_error;
    }
    if (preview_filename.empty() && raw_filename.empty()) {
        slot.last_error = files.empty()
            ? "no files were downloaded after capture"
            : "download completed but no recognized camera image file was received";
        timings.total_ms = elapsed_ms(capture_started_at);
        return slot.last_error;
    }
    slot.last_error.clear();
    slot.state = "connected";
    timings.total_ms = elapsed_ms(capture_started_at);
    return {};
}

std::string camera_to_json(const CameraInfo& camera) {
    const auto& slot = camera.index >= 0 && camera.index < MAX_SLOTS ? g_slots[camera.index] : g_slots[0];
    std::ostringstream json;
    json
        << "{"
        << "\"sdk_index\":" << camera.index << ","
        << "\"model\":" << json_string(camera.model) << ","
        << "\"serial\":" << json_string(camera.serial) << ","
        << "\"interface\":" << json_string(camera.iface) << ","
        << "\"connected\":" << (slot.connected ? "true" : "false") << ","
        << "\"ready\":" << (slot.connected ? "true" : "false") << ","
        << "\"state\":" << json_string(slot.state.empty() ? "discovered" : slot.state) << ","
        << "\"last_error\":" << json_string(slot.last_error)
        << "}";
    return json.str();
}

void write_json(const std::string& json) {
    std::cout << json << std::endl;
}

int run_enumerate_once() {
    if (!SCRSDK::Init()) {
        std::cerr << "failed to initialize sony sdk" << std::endl;
        return 1;
    }
    const auto cameras = enumerate_cameras();
    std::cout << "{\"ok\":true,\"command\":\"enumerate\",\"count\":" << cameras.size() << ",\"cameras\":[";
    for (size_t i = 0; i < cameras.size(); ++i) {
        if (i) std::cout << ",";
        std::cout << camera_to_json(cameras[i]);
    }
    std::cout << "]}" << std::endl;
    release_enumeration();
    SCRSDK::Release();
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "--enumerate-once") {
        return run_enumerate_once();
    }

    if (!SCRSDK::Init()) {
        write_json("{\"ok\":false,\"command\":\"init\",\"error\":\"failed to initialize sony sdk\"}");
        return 1;
    }

    std::string line;
    while (std::getline(std::cin, line)) {
        const auto parts = split_command(line);
        if (parts.empty()) continue;
        const auto& command = parts[0];

        if (command == "quit") {
            write_json("{\"ok\":true,\"command\":\"quit\"}");
            break;
        }

        if (command == "enumerate") {
            const auto cameras = enumerate_cameras();
            std::ostringstream json;
            json << "{\"ok\":true,\"command\":\"enumerate\",\"count\":" << cameras.size() << ",\"cameras\":[";
            for (size_t i = 0; i < cameras.size(); ++i) {
                if (i) json << ",";
                json << camera_to_json(cameras[i]);
            }
            json << "]}";
            write_json(json.str());
            continue;
        }

        if ((command == "connect" || command == "capture" || command == "health" || command == "disconnect") && parts.size() < 2) {
            write_json("{\"ok\":false,\"command\":\"" + command + "\",\"error\":\"missing camera index\"}");
            continue;
        }

        if (parts.size() < 2) {
            write_json("{\"ok\":false,\"command\":" + json_string(command) + ",\"error\":\"unknown command\"}");
            continue;
        }
        int index = -1;
        try {
            index = std::stoi(parts[1]);
        } catch (const std::exception&) {
            index = -1;
        }
        if (index < 0 || index >= MAX_SLOTS) {
            write_json("{\"ok\":false,\"command\":" + json_string(command) + ",\"error\":\"invalid camera index\"}");
            continue;
        }

        if (command == "connect") {
            if (parts.size() < 3) {
                write_json("{\"ok\":false,\"command\":\"connect\",\"error\":\"missing save directory\"}");
                continue;
            }
            const auto error = connect_camera(index, from_utf8(parts[2]));
            const auto& slot = g_slots[index];
            write_json(
                std::string("{\"ok\":") + (error.empty() ? "true" : "false") +
                ",\"command\":\"connect\",\"sdk_index\":" + std::to_string(index) +
                ",\"state\":" + json_string(slot.state) +
                ",\"ready\":" + (slot.connected ? "true" : "false") +
                ",\"error\":" + json_string(error) + "}"
            );
            continue;
        }

        if (command == "health") {
            auto cameras = enumerate_cameras();
            std::string model;
            std::string serial;
            std::string iface = "USB";
            for (const auto& camera : cameras) {
                if (camera.index == index) {
                    model = camera.model;
                    serial = camera.serial;
                    iface = camera.iface;
                    break;
                }
            }
            auto& slot = g_slots[index];
            write_json(
                std::string("{\"ok\":true,\"command\":\"health\",\"sdk_index\":") + std::to_string(index) +
                ",\"connected\":" + (slot.connected ? "true" : "false") +
                ",\"ready\":" + (slot.connected ? "true" : "false") +
                ",\"state\":" + json_string(slot.state) +
                ",\"last_error\":" + json_string(slot.last_error) +
                ",\"model\":" + json_string(model) +
                ",\"serial\":" + json_string(serial) +
                ",\"interface\":" + json_string(iface) +
                "}"
            );
            continue;
        }

        if (command == "disconnect") {
            disconnect_slot(index);
            write_json("{\"ok\":true,\"command\":\"disconnect\",\"sdk_index\":" + std::to_string(index) + "}");
            continue;
        }

        if (command == "capture") {
            if (parts.size() < 3) {
                write_json("{\"ok\":false,\"command\":\"capture\",\"error\":\"missing timeout\"}");
                continue;
            }
            std::string preview_filename;
            std::string preview_format;
            std::string raw_filename;
            CaptureTimings timings;
            int timeout_ms = 0;
            try {
                timeout_ms = std::stoi(parts[2]);
            } catch (const std::exception&) {
                timeout_ms = 0;
            }
            if (timeout_ms <= 0) {
                write_json("{\"ok\":false,\"command\":\"capture\",\"error\":\"invalid capture timeout\"}");
                continue;
            }
            const auto error = capture_camera(index, timeout_ms, preview_filename, preview_format, raw_filename, timings);
            const auto& slot = g_slots[index];
            write_json(
                std::string("{\"ok\":") + (error.empty() ? "true" : "false") +
                ",\"command\":\"capture\",\"sdk_index\":" + std::to_string(index) +
                ",\"preview_filename\":" + json_string(preview_filename) +
                ",\"preview_format\":" + json_string(preview_format.empty() ? "jpeg" : preview_format) +
                ",\"raw_filename\":" + json_string(raw_filename) +
                ",\"model\":" + json_string(slot.model) +
                ",\"serial\":" + json_string(slot.serial) +
                ",\"timings\":" + capture_timings_to_json(timings) +
                ",\"error\":" + json_string(error) + "}"
            );
            continue;
        }

        write_json("{\"ok\":false,\"command\":\"" + json_escape(command) + "\",\"error\":\"unknown command\"}");
    }

    for (int index = 0; index < MAX_SLOTS; ++index) {
        disconnect_slot(index);
    }
    release_enumeration();
    SCRSDK::Release();
    return 0;
}
