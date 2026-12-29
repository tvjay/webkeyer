// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#pragma once
// Load of the NVIDIA GPUs in this server, for the control page: [{name, load, encoder, memoryUsedMB, memoryTotalMB}].
// The driver's own library (NVML) is loaded when it is there; without it the list is empty.
#include <nlohmann/json.hpp>

nlohmann::ordered_json gpuStatus();
