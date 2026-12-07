// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Out-of-process "system" worker domain hosting WinRT (Bluetooth Radio, SMTC,
// Toast notifications + wpndatabase.db), WLAN, WASAPI volume, WMI/DDC-CI
// brightness, PowrProf power modes, battery, and Windows theme/radio flags.

#pragma once

#include "domain-handler.h"

#include <memory>

namespace winome {

std::unique_ptr<IWorkerDomainHandler> create_system_domain_handler();

}  // namespace winome
