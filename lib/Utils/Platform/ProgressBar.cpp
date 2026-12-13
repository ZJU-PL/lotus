#include "Utils/Platform/ProgressBar.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <sys/ioctl.h>
#include <unistd.h>

// Constructs a progress bar with the given title, style, and update frequency.
ProgressBar::ProgressBar(const std::string &Title, ProgressBarStyle Style,
                         float UpdateFrequency)
    : Title(Title), Style(Style), UpdateFrequency(UpdateFrequency) {

  // A progress bar is terminal UI. Do not emit cursor controls into pipes or
  // redirected logs used by batch analyses.
  Enabled = isatty(STDOUT_FILENO) != 0;
  if (!Enabled)
    return;

  LastResizeCheckTime = std::chrono::steady_clock::now();

  struct winsize WinSize{};
  ioctl(STDOUT_FILENO, TIOCGWINSZ, &WinSize);
  if (WinSize.ws_col > 80) {
    WindowWidth = 80;
  } else if (WinSize.ws_col >= Title.length() + 15) {
    WindowWidth = WinSize.ws_col - Title.length() - 15;
  } else {
    WindowWidth = 0;
  }

  if (WindowWidth < 15) {
    ProgressBuffer = nullptr;
    return;
  }

  ProgressBuffer = (char *)malloc(sizeof(char) * (WindowWidth + 1));
  if (Style == PBS_BGCStyle) {
    memset(ProgressBuffer, 0x00, WindowWidth + 1);
  } else {
    memset(ProgressBuffer, 32, WindowWidth);
    memset(ProgressBuffer + WindowWidth, 0x00, 1);
  }
}

// Displays the current progress percentage.
void ProgressBar::showProgressSlow(float Percent) {
  if (!Enabled)
    return;

  if (Percent < 0.0f)
    Percent = 0.0f;
  else if (Percent > 1.0f)
    Percent = 1.0f;

  const auto Now = std::chrono::steady_clock::now();
  if (Percent == 0.0f) {
    if (HasRenderedInitial)
      return;
    HasRenderedInitial = true;
  } else if (Percent == 1.0f) {
    if (HasRenderedComplete)
      return;
    HasRenderedComplete = true;
  } else {
    if (Percent - LastUpdatePercent < UpdateFrequency)
      return;
    if (LastRenderTime.time_since_epoch().count() != 0 &&
        (Now - LastRenderTime) < std::chrono::milliseconds(50)) {
      return;
    }
  }

  LastUpdatePercent = Percent;
  LastRenderTime = Now;

  // Throttle terminal size checks to avoid per-frame ioctl syscalls.
  if (Now - LastResizeCheckTime >= std::chrono::milliseconds(250)) {
    LastResizeCheckTime = Now;
    resize();
  }

  const auto Val = static_cast<unsigned>(Percent * static_cast<float>(WindowWidth));
  const int Pct = static_cast<int>(Percent * 100.0f);
  switch (this->Style) {
  case PBS_NumberStyle:
    printf("\r\033[K\033[?25l\033[37m\033[1m%s %d%%\033[?25h\033[0m\r",
           Title.c_str(), Pct);
    break;
  case PBS_CharacterStyle:
    if (ProgressBuffer) {
      memset(ProgressBuffer, '#', Val);
      printf("\r\033[K\033[?25l\033[37m\033[1m%s [%-s] %d%%\033[?25h\033[0m\r",
             Title.c_str(), ProgressBuffer, Pct);
    } else {
      printf("\r\033[K\033[?25l\033[37m\033[1m%s %d%%\033[?25h\033[0m\r",
             Title.c_str(), Pct);
    }
    break;
  case PBS_BGCStyle:
    if (ProgressBuffer) {
      memset(ProgressBuffer, 32, Val);
      printf("\r\033[K\033[?25l\033[31m\033[1m%s \033[47m %d%% %s\033[?25h\033[0m\r",
             Title.c_str(), Pct, ProgressBuffer);
    } else {
      printf("\r\033[K\033[?25l\033[37m\033[1m%s %d%%\033[?25h\033[0m\r",
             Title.c_str(), Pct);
    }
    break;
  default:
    assert(false && "Unknown style!");
  }
  fflush(stdout);
}

// Resizes the progress bar based on current terminal width.
void ProgressBar::resize() {
  if (!Enabled)
    return;

  unsigned CurrentWindowWidth;
  struct winsize WinSize{};
  ioctl(STDOUT_FILENO, TIOCGWINSZ, &WinSize);
  if (WinSize.ws_col > 80) {
    CurrentWindowWidth = 80;
  } else if (WinSize.ws_col >= Title.length() + 15) {
    CurrentWindowWidth = WinSize.ws_col - Title.length() - 15;
  } else {
    CurrentWindowWidth = 0;
  }

  if (CurrentWindowWidth < 15) {
    free(ProgressBuffer);
    ProgressBuffer = nullptr;
    WindowWidth = 0;
    return;
  }

  if (WindowWidth == CurrentWindowWidth && ProgressBuffer != nullptr) {
    return;
  }

  WindowWidth = CurrentWindowWidth;
  ProgressBuffer =
      (char *)realloc(ProgressBuffer, sizeof(char) * (WindowWidth + 1));
  if (Style == PBS_BGCStyle) {
    memset(ProgressBuffer, 0x00, WindowWidth + 1);
  } else {
    memset(ProgressBuffer, 32, WindowWidth);
    memset(ProgressBuffer + WindowWidth, 0x00, 1);
  }
}

// Resets the progress bar to 0%.
void ProgressBar::reset() {
  LastUpdatePercent = 0;
  HasRenderedInitial = false;
  HasRenderedComplete = false;
  LastRenderTime = {};
  if (ProgressBuffer) {
    if (Style == PBS_BGCStyle) {
      memset(ProgressBuffer, 0x00, WindowWidth + 1);
    } else {
      memset(ProgressBuffer, 32, WindowWidth);
      memset(ProgressBuffer + WindowWidth, 0x00, 1);
    }
  }
}

// Destructor cleans up the progress buffer.
ProgressBar::~ProgressBar() {
  if (ProgressBuffer) {
    free(ProgressBuffer);
    ProgressBuffer = nullptr;
  }
}
