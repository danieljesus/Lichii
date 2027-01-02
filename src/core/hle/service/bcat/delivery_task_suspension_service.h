// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/hle/service/service.h"

namespace Service::BCAT {

/// Holds an application's delivery tasks back for as long as it is open. It has no commands.
class IDeliveryTaskSuspensionService final
    : public ServiceFramework<IDeliveryTaskSuspensionService> {
public:
    explicit IDeliveryTaskSuspensionService(Core::System& system_)
        : ServiceFramework{system_, "IDeliveryTaskSuspensionService"} {}
};

} // namespace Service::BCAT
