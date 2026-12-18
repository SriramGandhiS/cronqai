#pragma once
#include "common.h"
namespace cronq {
namespace browser {
void SetCompositionHosting(bool enabled);
bool IsCompositionHosting();
void CommitComposition();
bool ForwardWheelMessage(UINT msg, WPARAM wp, LPARAM lp);
void Recover(unsigned index, unsigned generation);
void RefreshAppearance();
bool Init(HWND parent);
void Cleanup();
bool IsAvailable();
bool IsUiVisible();
const std::string& FailureReason();
void SetActiveApp(const std::string&);
void Load(const std::string&);
void LoadInBrowser(const std::string&);
void LoadInChatGpt(const std::string&);
void LoadInClaude(const std::string&);
void LoadInGemini(const std::string&);
void GoBack();
void GoForward();
void Reload();
void Stop();
void GoHome();
bool CanGoBack();
bool IsLoading();
double Progress();
std::string CurrentUri();
std::string CurrentTitle();
void Pause();
void Resume();
void UniversalReset();
void ResizeContent(const RECT&);
void ResizeHost();
bool HasPopup();
void ClosePopup();
bool PostUiMessage(const std::string&);

void DispatchKeyEvent(WPARAM vk, LPARAM lParam);
void DispatchClipboardAction(WPARAM vk, LPARAM lParam);
void PasteImageOrText();
void SetUrlInputFocused(bool focused);
void NotifyPointerClick();
void SetGhost(bool ghost);
void SetSecondary(bool secondary);
void SetCompositionOpacity(float alpha);
}  // namespace browser
}  // namespace cronq
