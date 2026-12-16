// SPDX-License-Identifier: MIT
// From Pectin by Cosmo (github.com/Cosmo/pectin), used with permission.
#pragma once
#include "../v3d71_hw.hpp"

namespace ravyn::v3d_svc {

template <class T, class U> struct IsSame {
    static constexpr bool value = false;
};
template <class T> struct IsSame<T, T> {
    static constexpr bool value = true;
};

inline IOReturn completion(bool finished) noexcept {
    return finished ? kIOReturnSuccess : kIOReturnIOError;
}

inline IOReturn completion(v3d::JobOutcome outcome) noexcept {
    switch (outcome) {
    case v3d::JobOutcome::Succeeded:
        return kIOReturnSuccess;
    case v3d::JobOutcome::Pending:
        return static_cast<IOReturn>(0xe00002d6U); // kIOReturnTimeout
    case v3d::JobOutcome::Failed:
        return kIOReturnIOError;
    case v3d::JobOutcome::Cancelled:
        return kIOReturnAborted;
    case v3d::JobOutcome::Expired:
        return kIOReturnNotFound;
    }
    return kIOReturnError;
}

inline IOReturn completion(v3d::V2Result result) noexcept {
    using Status = v3d::V2Result;
    switch (result) {
    case Status::kOk:
        return kIOReturnSuccess;
    case Status::kRejected:
        return static_cast<IOReturn>(0xe00002e2U); // kIOReturnNotPermitted
    case Status::kQueueFull:
        return kIOReturnBusy;
    case Status::kOffline:
        return kIOReturnNotReady;
    case Status::kBadArgs:
        return kIOReturnBadArgument;
    }
    return kIOReturnBadArgument;
}

// Infer the wire size and completion contract directly from the engine entry point.
// Queued work needs a receipt. A synchronous caller can discard its duration.
template <class Result, class Job>
IOReturn submit(IOExternalMethodArguments &request, uintptr_t owner,
                Result (*run)(const Job &, uintptr_t, uint64_t *) noexcept) noexcept {
    const bool output = request.scalarOutput && request.scalarOutputCount;
    if (!request.structureInput || request.structureInputSize < sizeof(Job) ||
        (IsSame<Result, v3d::V2Result>::value && !output))
        return kIOReturnBadArgument;

    Job copy;
    mem_copy(&copy, request.structureInput, sizeof copy);
    uint64_t value = 0;
    const auto status = completion(run(copy, owner, &value));
    if (status == kIOReturnSuccess && output) {
        request.scalarOutput[0] = value;
        request.scalarOutputCount = 1;
    }
    return status;
}

// Check reply capacity before creating a buffer, even if the operation may hit a cache.
template <class Acquire>
IOReturn publish_buffer(IOExternalMethodArguments &request, IOReturn failure, Acquire acquire) noexcept {
    if (!request.scalarOutput || request.scalarOutputCount < 3) return kIOReturnBadArgument;
    v3d::BoCreateResult result{};
    if (!acquire(result)) return failure;
    request.scalarOutput[0] = result.handle;
    request.scalarOutput[1] = result.gpu_va;
    request.scalarOutput[2] = result.aligned_size;
    request.scalarOutputCount = 3;
    return kIOReturnSuccess;
}

} // namespace ravyn::v3d_svc
