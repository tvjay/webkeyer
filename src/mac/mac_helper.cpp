// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
// Chromium helper process (GPU, renderer, ...) for the macOS app bundle.
#include "include/cef_app.h"
#include "include/wrapper/cef_library_loader.h"

int main(int argc, char* argv[]) {
  CefScopedLibraryLoader loader;
  if (!loader.LoadInHelper()) return 1;
  CefMainArgs args(argc, argv);
  return CefExecuteProcess(args, nullptr, nullptr);
}
