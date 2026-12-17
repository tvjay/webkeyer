// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#pragma once
#include <string>

// Extracts a .zip held in memory into destDir (which must exist). Only regular files and folders are
// written; absolute paths, "..", symlinks, encrypted and zip64 entries are refused. Limits guard
// against zip bombs. Returns false with a message in err.
bool extractZip(const std::string& data, const std::string& destDir, std::string& err,
                size_t maxTotal = (size_t)2 << 30, size_t maxEntries = 20000);
