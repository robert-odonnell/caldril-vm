#include <Windows.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <future>
#include <memory>
#include <string>

#include "stdhost/console.h"

namespace {

// SERVICE-IO-006(2): a real Enter key must complete a pending readLine.
// Redirected stdin bypasses the Windows terminal code entirely.
int readEditedLine() {
  DWORD pid = 0;
  if (GetConsoleProcessList(&pid, 1) != 1 || pid != GetCurrentProcessId())
    return 1; // Never send keys to a shared console.
  const auto input = GetStdHandle(STD_INPUT_HANDLE);
  DWORD mode = 0;
  if (!GetConsoleMode(input, &mode) || !(mode & ENABLE_LINE_INPUT))
    return 2;

  caldril::host::Console console;
  auto result = std::make_shared<std::promise<std::string>>();
  auto line = result->get_future();
  console.readLine([result](std::string text) { result->set_value(std::move(text)); },
                   [] { return false; });

  std::array<INPUT_RECORD, 4> keys{};
  const auto key = [&](size_t i, WORD code, wchar_t character) {
    keys[i].EventType = KEY_EVENT;
    auto& event = keys[i].Event.KeyEvent;
    event.bKeyDown = TRUE;
    event.wRepeatCount = 1;
    event.wVirtualKeyCode = code;
    event.uChar.UnicodeChar = character;
  };
  key(0, 'A', L'a');
  key(1, 'B', L'b');
  key(2, VK_BACK, L'\b');
  key(3, VK_RETURN, L'\r');
  DWORD written = 0;
  if (!WriteConsoleInputW(input, keys.data(), static_cast<DWORD>(keys.size()), &written) ||
      written != keys.size())
    return 3;
  if (line.wait_for(std::chrono::seconds(3)) != std::future_status::ready)
    return 4;
  return line.get() == "a" ? 0 : 5;
}

} // namespace

int main(int argc, char**) {
  if (argc == 2)
    return readEditedLine();

  // Isolate both the keystrokes and the lifetime of the stdin reader.
  wchar_t exe[MAX_PATH];
  const auto length = GetModuleFileNameW(nullptr, exe, MAX_PATH);
  if (length == 0 || length >= MAX_PATH)
    return 1;
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESHOWWINDOW;
  startup.wShowWindow = SW_HIDE;
  PROCESS_INFORMATION child{};
  wchar_t command[] = L"console-test --child";
  if (!CreateProcessW(exe, command, nullptr, nullptr, FALSE, CREATE_NEW_CONSOLE,
                      nullptr, nullptr, &startup, &child))
    return 1;
  CloseHandle(child.hThread);
  DWORD status = 1;
  if (WaitForSingleObject(child.hProcess, 10000) == WAIT_OBJECT_0)
    GetExitCodeProcess(child.hProcess, &status);
  else
    TerminateProcess(child.hProcess, 1);
  CloseHandle(child.hProcess);
  if (status != 0)
    std::fprintf(stderr, "Windows console input test failed (child status %lu)\n", status);
  return status == 0 ? 0 : 1;
}
