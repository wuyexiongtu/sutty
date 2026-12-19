#include "host_key_dialog.h"

#include <windows.h>

#include <algorithm>
#include <cwchar>
#include <string>
#include <utility>

namespace sutty {
namespace {

std::wstring WideKeyType(const std::string& key_type) {
    if (key_type.empty()) {
        return L"unknown";
    }
    const int count = MultiByteToWideChar(
        CP_UTF8, 0, key_type.c_str(), static_cast<int>(key_type.size()),
        nullptr, 0);
    if (count <= 0) {
        return L"unknown";
    }
    std::wstring wide(static_cast<std::size_t>(count), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8, 0, key_type.c_str(), static_cast<int>(key_type.size()),
            wide.data(), count) != count) {
        return L"unknown";
    }
    return wide;
}

std::wstring FallbackFingerprint() {
    return L"无法计算指纹";
}

}  // namespace

std::wstring BuildHostKeyPromptText(const ssh::HostKeyInfo& host_key) {
    std::wstring text;
    text.reserve(512);
    text.append(L"请核对服务器返回的主机密钥。\n\n");
    if (host_key.jump_count > 1) {
        if (host_key.jump_index > 0) {
            text.append(L"节点位置：jump ");
            text.append(std::to_wstring(host_key.jump_index));
            text.append(L"/");
            text.append(std::to_wstring(host_key.jump_count));
            text.append(L"\n");
        } else {
            text.append(L"节点位置：target via ");
            text.append(std::to_wstring(host_key.jump_count));
            text.append(L" jumps\n");
        }
    }
    text.append(L"服务器：");
    text.append(host_key.host);
    text.push_back(L':');
    text.append(std::to_wstring(host_key.port));
    text.append(L"\n密钥类型：");
    text.append(WideKeyType(host_key.key_type));
    text.append(L"\nSHA-256 指纹：");
    const std::wstring fingerprint =
        ssh::HostKeyFingerprintSha256(host_key.key_blob);
    text.append(fingerprint.empty() ? FallbackFingerprint() : fingerprint);
    text.append(
        L"\n\n仅本次运行信任。再次连接同一服务器时将复用本次决定；"
        L"密钥变化会直接阻止连接。\n"
        L"默认按钮为“取消”。");
    return text;
}

HostKeyDialogResult ShowHostKeyDialog(HWND owner,
                                      const ssh::HostKeyInfo& host_key) {
    std::wstring text;
    try {
        text = BuildHostKeyPromptText(host_key);
    } catch (...) {
        return HostKeyDialogResult::kFailed;
    }
    if (text.empty()) {
        return HostKeyDialogResult::kFailed;
    }

    const int result = MessageBoxW(
        owner, text.c_str(), L"sutty 主机密钥验证", kHostKeyDialogFlags);
    if (result == IDOK) {
        return HostKeyDialogResult::kAccepted;
    }
    if (result == IDCANCEL || result == IDCLOSE) {
        return HostKeyDialogResult::kCanceled;
    }
    return HostKeyDialogResult::kFailed;
}

}  // namespace sutty
