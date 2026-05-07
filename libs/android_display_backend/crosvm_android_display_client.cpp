/*
 * Copyright 2024 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <aidl/android/crosvm/BnCrosvmAndroidDisplayService.h>
#include <aidl/android/system/virtualizationservice_internal/IVirtualizationServiceInternal.h>
#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android-base/result.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <android/hardware_buffer.h>
#include <system/graphics.h> // for HAL_PIXEL_FORMAT_*

#include <atomic>
#include <cstdint>
#include <cstring>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <sys/mman.h>
#include <unistd.h>

#include "surface_control_dl.h"

using aidl::android::crosvm::BnCrosvmAndroidDisplayService;
using aidl::android::system::virtualizationservice_internal::IVirtualizationServiceInternal;
using aidl::android::view::Surface;

using android::base::Error;
using android::base::Result;

namespace {

std::atomic<uint64_t> gPixelAvfCopyBufferCount{0};
std::atomic<uint64_t> gPixelAvfNativeWindowLockCount{0};
std::atomic<uint64_t> gPixelAvfNativeWindowPostCount{0};
std::atomic<uint64_t> gPixelAvfAhbSetBufferAttemptCount{0};
std::atomic<uint64_t> gPixelAvfAhbSetBufferSuccessCount{0};
std::atomic<uint64_t> gPixelAvfFlipToCount{0};
std::atomic<uint64_t> gPixelAvfSyntheticAhbAttemptCount{0};
std::atomic<uint64_t> gPixelAvfSyntheticAhbAllocateCount{0};
std::atomic<uint64_t> gPixelAvfSyntheticAhbFlipCount{0};
std::atomic<uint64_t> gPixelAvfSyntheticAhbFailureCount{0};
std::atomic<uint64_t> gPixelAvfSyntheticAhbSerial{0};
std::atomic<uint64_t> gPixelAvfSetNativeSurfaceCount{0};
std::atomic<uint64_t> gPixelAvfSurfaceControlCreateSuccessCount{0};
std::atomic<uint64_t> gPixelAvfSurfaceControlCreateFailureCount{0};
std::atomic<uint64_t> gPixelAvfSyntheticAhbPendingSurfaceCount{0};
std::atomic<uint64_t> gPixelAvfAhbCopyFlipLockCount{0};
std::atomic<uint64_t> gPixelAvfAhbCopyFlipPostCount{0};
std::atomic<uint64_t> gPixelAvfAhbCopyFlipAllocateCount{0};
std::atomic<uint64_t> gPixelAvfAhbCopyFlipFailureCount{0};
std::atomic<uint64_t> gPixelAvfAhbBridgeAttachCount{0};
std::atomic<uint64_t> gPixelAvfAhbBridgePostCount{0};
std::atomic<uint64_t> gPixelAvfAhbBridgePostSerial{0};
std::atomic<uint64_t> gPixelAvfAhbBridgeReleaseCallbackCount{0};
std::atomic<uint64_t> gPixelAvfAhbBridgeFailureCount{0};
std::atomic<uint64_t> gPixelAvfAhbCopyFlipReplayCount{0};
std::atomic<uint64_t> gPixelAvfShmToAhbAttemptCount{0};
std::atomic<uint64_t> gPixelAvfShmToAhbMapCount{0};
std::atomic<uint64_t> gPixelAvfShmToAhbPostCount{0};
std::atomic<uint64_t> gPixelAvfShmToAhbFailureCount{0};

static bool isPixelAvfSyntheticAhbBridgeEnabled() {
    return android::base::GetBoolProperty("debug.pixelavf.synthetic_ahb_bridge", false);
}

static bool isPixelAvfAhbCopyFlipEnabled() {
    return android::base::GetBoolProperty("debug.pixelavf.ahb_copy_flip", false);
}

static void logPixelAvfCounter(const char* event, uint64_t count) {
    if (count <= 5 || count % 120 == 0) {
        LOG(INFO) << "PixelAVFZeroCopy event=" << event << " count=" << count;
    }
}

static void pixelAvfAhbBridgeOnBufferRelease(void* context, int releaseFenceFd) {
    const auto serial = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(context));
    const uint64_t count = ++gPixelAvfAhbBridgeReleaseCallbackCount;
    LOG(INFO) << "PixelAVFZeroCopy event=ahb_bridge_buffer_release"
              << " count=" << count
              << " serial=" << serial
              << " release_fence_fd=" << releaseFenceFd;
    if (releaseFenceFd >= 0) {
        close(releaseFenceFd);
        LOG(INFO) << "PixelAVFZeroCopy event=ahb_bridge_release_fence_closed serial=" << serial;
    }
}


class PixelAvfAhbBridge {
public:
    explicit PixelAvfAhbBridge(const std::string& name) : mName(name) {}

    void setSurfaceControlLocked(ASurfaceControl* surfaceControl) {
        mSurfaceControl = surfaceControl;
        if (mSurfaceControl != nullptr) {
            logPixelAvfCounter("ahb_bridge_attach", ++gPixelAvfAhbBridgeAttachCount);
            LOG(INFO) << "PixelAVFZeroCopy event=ahb_bridge_attach surface=" << mName;
        }
    }

    bool isReadyLocked() const {
        return mSurfaceControl != nullptr && SurfaceControl::GetInstance().IsSupported();
    }

    Result<void> postLocked(AHardwareBuffer* ahb, int acquireFenceFd = -1) {
        auto& sc = SurfaceControl::GetInstance();
        if (ahb == nullptr) {
            logPixelAvfCounter("ahb_bridge_failure", ++gPixelAvfAhbBridgeFailureCount);
            return Error() << "AHB bridge got null buffer";
        }
        if (!sc.IsSupported()) {
            logPixelAvfCounter("ahb_bridge_failure", ++gPixelAvfAhbBridgeFailureCount);
            return Error() << "SurfaceControl is not supported";
        }
        if (!mSurfaceControl) {
            logPixelAvfCounter("ahb_bridge_failure", ++gPixelAvfAhbBridgeFailureCount);
            return Error() << "AHB bridge has no SurfaceControl";
        }

        AHardwareBuffer_Desc desc = {};
        AHardwareBuffer_describe(ahb, &desc);
        const uint64_t serial = ++gPixelAvfAhbBridgePostSerial;
        LOG(INFO) << "PixelAVFZeroCopy event=ahb_bridge_post_detail surface=" << mName
                  << " serial=" << serial
                  << " ahb=" << ahb
                  << " width=" << desc.width
                  << " height=" << desc.height
                  << " layers=" << desc.layers
                  << " format=" << desc.format
                  << " usage=" << desc.usage
                  << " stride=" << desc.stride
                  << " acquire_fence_fd=" << acquireFenceFd;

        auto transaction = sc.ASurfaceTransaction_create();
        if (!transaction) {
            logPixelAvfCounter("ahb_bridge_failure", ++gPixelAvfAhbBridgeFailureCount);
            return Error() << "Failed to create ASurfaceTransaction";
        }
        // ASurfaceControl children can otherwise stay hidden or lose the z-order race with
        // Terminal's regular SurfaceView buffer. Make this diagnostic bridge layer explicit.
        sc.ASurfaceTransaction_setVisibility(transaction, mSurfaceControl,
                                             ASURFACE_TRANSACTION_VISIBILITY_SHOW);
        sc.ASurfaceTransaction_setZOrder(transaction, mSurfaceControl, 1);
        if (sc.HasBufferWithRelease()) {
            LOG(INFO) << "PixelAVFZeroCopy event=ahb_bridge_set_buffer_with_release"
                      << " surface=" << mName
                      << " serial=" << serial;
            sc.ASurfaceTransaction_setBufferWithRelease(
                    transaction, mSurfaceControl, ahb, acquireFenceFd,
                    reinterpret_cast<void*>(static_cast<uintptr_t>(serial)),
                    pixelAvfAhbBridgeOnBufferRelease);
        } else {
            LOG(INFO) << "PixelAVFZeroCopy event=ahb_bridge_set_buffer_legacy"
                      << " surface=" << mName << " serial=" << serial;
            sc.ASurfaceTransaction_setBuffer(transaction, mSurfaceControl, ahb, acquireFenceFd);
        }
        sc.ASurfaceTransaction_apply(transaction);
        sc.ASurfaceTransaction_delete(transaction);
        LOG(INFO) << "PixelAVFZeroCopy event=ahb_bridge_post_visible surface=" << mName;
        logPixelAvfCounter("ahb_bridge_post", ++gPixelAvfAhbBridgePostCount);
        return {};
    }

private:
    std::string mName;
    ASurfaceControl* mSurfaceControl = nullptr;
};

class SinkANativeWindow_Buffer {
public:
    Result<void> configure(uint32_t width, uint32_t height, int format) {
        if (format != HAL_PIXEL_FORMAT_BGRA_8888) {
            return Error() << "Pixel format " << format << " is not BGRA_8888.";
        }

        mBufferBits.resize(width * height * 4);
        mBuffer = ANativeWindow_Buffer{
                .width = static_cast<int32_t>(width),
                .height = static_cast<int32_t>(height),
                .stride = static_cast<int32_t>(width),
                .format = format,
                .bits = mBufferBits.data(),
        };
        return {};
    }

    operator ANativeWindow_Buffer&() { return mBuffer; }

private:
    ANativeWindow_Buffer mBuffer;
    std::vector<uint8_t> mBufferBits;
};

static Result<void> copyBuffer(ANativeWindow_Buffer& from, ANativeWindow_Buffer& to) {
    logPixelAvfCounter("copy_buffer", ++gPixelAvfCopyBufferCount);
    if (from.width != to.width || from.height != to.height) {
        return Error() << "dimension mismatch. from=(" << from.width << ", " << from.height << ") "
                       << "to=(" << to.width << ", " << to.height << ")";
    }
    uint32_t* dst = reinterpret_cast<uint32_t*>(to.bits);
    uint32_t* src = reinterpret_cast<uint32_t*>(from.bits);
    size_t bytes_on_line = to.width * 4; // 4 bytes per pixel
    for (int32_t h = 0; h < to.height; h++) {
        memcpy(dst + (h * to.stride), src + (h * from.stride), bytes_on_line);
    }
    return {};
}

// Wrapper which contains the latest available Surface/ANativeWindow from the DisplayService, if
// available. A Surface/ANativeWindow may not always be available if, for example, the VmLauncherApp
// on the other end of the DisplayService is not in the foreground / is paused.
class AndroidDisplaySurface {
public:
    AndroidDisplaySurface(const std::string& name) : mName(name), mAhbBridge(name) {}

    Result<void> setNativeSurface(const Surface& surface) {
        logPixelAvfCounter("set_native_surface", ++gPixelAvfSetNativeSurfaceCount);
        bool shouldAttemptSyntheticAhb = false;
        bool shouldReplayLastFrameViaAhb = false;
        {
            std::lock_guard lk(mSurfaceMutex);
            auto& sc = SurfaceControl::GetInstance();
            if (mSurfaceControl && sc.IsSupported()) {
                mAhbBridge.setSurfaceControlLocked(nullptr);
                sc.ASurfaceControl_release(mSurfaceControl);
            }
            mSurfaceControl = nullptr;
            releaseSyntheticAhbBufferLocked();
            releaseAhbCopyFlipBufferLocked();

            mNativeSurface = std::make_unique<Surface>(surface.get());
            mNativeSurfaceNeedsConfiguring = true;
            Surface* nativeSurface = mNativeSurface.get();
            if (!nativeSurface) {
                logPixelAvfCounter("surface_control_create_failure",
                                   ++gPixelAvfSurfaceControlCreateFailureCount);
                return Error() << "Failed to get Surface";
            }

            ANativeWindow* anw = nativeSurface->get();
            const bool supported = sc.IsSupported();
            LOG(INFO) << "PixelAVFZeroCopy event=surface_control_probe surface=" << mName
                      << " supported=" << supported << " has_anw=" << (anw != nullptr);
            if (supported && anw != nullptr) {
                mSurfaceControl = sc.ASurfaceControl_createFromWindow(anw, mName.c_str());
            }
            if (!mSurfaceControl) {
                mAhbBridge.setSurfaceControlLocked(nullptr);
                logPixelAvfCounter("surface_control_create_failure",
                                   ++gPixelAvfSurfaceControlCreateFailureCount);
                LOG(WARNING) << "PixelAVFZeroCopy event=surface_control_create_failed surface="
                             << mName << " supported=" << supported
                             << " has_anw=" << (anw != nullptr);
            } else {
                mAhbBridge.setSurfaceControlLocked(mSurfaceControl);
                logPixelAvfCounter("surface_control_create_success",
                                   ++gPixelAvfSurfaceControlCreateSuccessCount);
                LOG(INFO) << "PixelAVFZeroCopy event=surface_control_create_success surface="
                          << mName << " pending=" << mSyntheticAhbBridgePending
                          << " has_dims=" << mRequestedSurfaceDimensions.has_value();
                shouldAttemptSyntheticAhb = isPixelAvfSyntheticAhbBridgeEnabled() &&
                        (mSyntheticAhbBridgePending || mRequestedSurfaceDimensions.has_value());
                shouldReplayLastFrameViaAhb = isPixelAvfAhbCopyFlipEnabled() &&
                        mRequestedSurfaceDimensions.has_value();
            }
        }

        mNativeSurfaceReady.notify_one();

        if (shouldAttemptSyntheticAhb) {
            if (auto ret = drawSyntheticAhbBridgeFrame("set_native_surface_late_retry"); !ret.ok()) {
                LOG(WARNING) << "PixelAVFZeroCopy event=synthetic_ahb_bridge_failed phase=set_native_surface_late_retry error="
                             << ret.error();
            }
        }

        if (shouldReplayLastFrameViaAhb) {
            if (auto ret = replayLastFrameViaAhbBridge("set_native_surface_late_replay"); !ret.ok()) {
                LOG(WARNING) << "PixelAVFZeroCopy event=ahb_copy_flip_replay_failed phase=set_native_surface_late_replay error="
                             << ret.error();
            }
        }

        return {};
    }

    void removeSurface() {
        {
            std::lock_guard lk(mSurfaceMutex);
            auto& sc = SurfaceControl::GetInstance();
            if (mSurfaceControl) {
                mAhbBridge.setSurfaceControlLocked(nullptr);
                if (sc.IsSupported()) sc.ASurfaceControl_release(mSurfaceControl);
                mSurfaceControl = nullptr;
            }
            releaseSyntheticAhbBufferLocked();
            releaseAhbCopyFlipBufferLocked();
            mSyntheticAhbBridgePending = false;
            mNativeSurface = nullptr;
        }
        mNativeSurfaceReady.notify_one();
    }

    Surface* getSurface() {
        std::unique_lock lk(mSurfaceMutex);
        return mNativeSurface.get();
    }

    bool ensureSurfaceControlLocked(const char* phase) {
        auto& sc = SurfaceControl::GetInstance();
        if (mSurfaceControl != nullptr && sc.IsSupported()) {
            return true;
        }

        Surface* nativeSurface = mNativeSurface.get();
        ANativeWindow* anw = nativeSurface != nullptr ? nativeSurface->get() : nullptr;
        const bool supported = sc.IsSupported();
        LOG(INFO) << "PixelAVFZeroCopy event=surface_control_ensure surface=" << mName
                  << " phase=" << phase << " supported=" << supported
                  << " has_surface=" << (nativeSurface != nullptr)
                  << " has_anw=" << (anw != nullptr)
                  << " had_surface_control=" << (mSurfaceControl != nullptr);
        if (!supported || anw == nullptr) {
            return false;
        }

        if (mSurfaceControl != nullptr) {
            mAhbBridge.setSurfaceControlLocked(nullptr);
            sc.ASurfaceControl_release(mSurfaceControl);
            mSurfaceControl = nullptr;
        }
        mSurfaceControl = sc.ASurfaceControl_createFromWindow(anw, mName.c_str());
        if (mSurfaceControl == nullptr) {
            logPixelAvfCounter("surface_control_create_failure",
                               ++gPixelAvfSurfaceControlCreateFailureCount);
            LOG(WARNING) << "PixelAVFZeroCopy event=surface_control_create_failed surface="
                         << mName << " phase=" << phase << " supported=" << supported
                         << " has_anw=" << (anw != nullptr);
            return false;
        }
        mAhbBridge.setSurfaceControlLocked(mSurfaceControl);
        logPixelAvfCounter("surface_control_create_success",
                           ++gPixelAvfSurfaceControlCreateSuccessCount);
        LOG(INFO) << "PixelAVFZeroCopy event=surface_control_create_success surface="
                  << mName << " phase=" << phase << " pending=" << mSyntheticAhbBridgePending
                  << " has_dims=" << mRequestedSurfaceDimensions.has_value();
        return true;
    }

    Result<void> configure(uint32_t width, uint32_t height) {
        {
            std::unique_lock lk(mSurfaceMutex);

            mRequestedSurfaceDimensions = Rect{
                    .width = width,
                    .height = height,
            };

            if (auto ret = mSinkBuffer.configure(width, height, kFormat); !ret.ok()) {
                return Error() << "Failed to configure sink buffer: " << ret.error();
            }
            if (auto ret = mSavedFrameBuffer.configure(width, height, kFormat); !ret.ok()) {
                return Error() << "Failed to configure saved frame buffer: " << ret.error();
            }
        }

        if (auto ret = drawSyntheticAhbBridgeFrame("configure"); !ret.ok()) {
            LOG(WARNING) << "PixelAVFZeroCopy event=synthetic_ahb_bridge_failed phase=configure error="
                         << ret.error();
        }
        return {};
    }

    void waitForNativeSurface() {
        std::unique_lock lk(mSurfaceMutex);
        mNativeSurfaceReady.wait(lk, [this] { return mNativeSurface != nullptr; });
    }

    Result<void> lock(ANativeWindow_Buffer* out_buffer) {
        std::unique_lock lk(mSurfaceMutex);

        Surface* surface = mNativeSurface.get();
        if (surface == nullptr) {
            // Surface not currently available but not necessarily an error
            // if, for example, the VmLauncherApp is not in the foreground.
            *out_buffer = mSinkBuffer;
            mLastBuffer = *out_buffer;
            return {};
        }

        if (isPixelAvfAhbCopyFlipEnabled() && mAhbBridge.isReadyLocked() &&
            mRequestedSurfaceDimensions) {
            const auto& dims = *mRequestedSurfaceDimensions;
            if (auto ret = ensureAhbCopyFlipBufferLocked(dims.width, dims.height); !ret.ok()) {
                logPixelAvfCounter("ahb_copy_flip_failure", ++gPixelAvfAhbCopyFlipFailureCount);
                LOG(WARNING) << "PixelAVFZeroCopy event=ahb_copy_flip_fallback reason=allocate_failed error="
                             << ret.error();
            } else {
                void* rawPixels = nullptr;
                int status = AHardwareBuffer_lock(mAhbCopyFlipBuffer,
                                                  AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
                                                  -1 /* fence */, nullptr /* rect */, &rawPixels);
                if (status != 0 || rawPixels == nullptr) {
                    logPixelAvfCounter("ahb_copy_flip_failure", ++gPixelAvfAhbCopyFlipFailureCount);
                    LOG(WARNING) << "PixelAVFZeroCopy event=ahb_copy_flip_fallback reason=lock_failed status="
                                 << status;
                } else {
                    AHardwareBuffer_Desc actualDesc{};
                    AHardwareBuffer_describe(mAhbCopyFlipBuffer, &actualDesc);
                    mAhbCopyFlipLocked = true;
                    mAhbCopyFlipNativeBuffer = ANativeWindow_Buffer{
                            .width = static_cast<int32_t>(dims.width),
                            .height = static_cast<int32_t>(dims.height),
                            .stride = static_cast<int32_t>(actualDesc.stride == 0 ? dims.width
                                                                                  : actualDesc.stride),
                            .format = kFormat,
                            .bits = rawPixels,
                    };
                    *out_buffer = mAhbCopyFlipNativeBuffer;
                    mLastBuffer = *out_buffer;
                    logPixelAvfCounter("ahb_copy_flip_lock", ++gPixelAvfAhbCopyFlipLockCount);
                    return {};
                }
            }
        }

        ANativeWindow* anw = surface->get();
        if (anw == nullptr) {
            return Error() << "Failed to get ANativeWindow";
        }

        if (mNativeSurfaceNeedsConfiguring) {
            if (!mRequestedSurfaceDimensions) {
                return Error() << "Surface dimension is not configured yet!";
            }
            const auto& dims = *mRequestedSurfaceDimensions;

            // Ensure locked buffers have our desired format.
            if (ANativeWindow_setBuffersGeometry(anw, dims.width, dims.height, kFormat) != 0) {
                return Error() << "Failed to set buffer geometry.";
            }

            mNativeSurfaceNeedsConfiguring = false;
        }

        if (ANativeWindow_lock(anw, out_buffer, nullptr) != 0) {
            return Error() << "Failed to lock window";
        }
        mLastBuffer = *out_buffer;
        logPixelAvfCounter("native_window_lock", ++gPixelAvfNativeWindowLockCount);
        return {};
    }

    Result<void> unlockAndPost() {
        AHardwareBuffer* ahbCopyFlipBufferToPost = nullptr;
        {
            std::unique_lock lk(mSurfaceMutex);
            if (mAhbCopyFlipLocked && mAhbCopyFlipBuffer != nullptr) {
                int releaseFence = -1;
                int status = AHardwareBuffer_unlock(mAhbCopyFlipBuffer, &releaseFence);
                if (releaseFence >= 0) close(releaseFence);
                mAhbCopyFlipLocked = false;
                if (status != 0) {
                    logPixelAvfCounter("ahb_copy_flip_failure", ++gPixelAvfAhbCopyFlipFailureCount);
                    return Error() << "AHB copy-flip unlock failed status=" << status;
                }
                AHardwareBuffer_acquire(mAhbCopyFlipBuffer);
                ahbCopyFlipBufferToPost = mAhbCopyFlipBuffer;
            }
        }

        if (ahbCopyFlipBufferToPost != nullptr) {
            auto ret = setBuffer(ahbCopyFlipBufferToPost);
            AHardwareBuffer_release(ahbCopyFlipBufferToPost);
            if (!ret.ok()) {
                logPixelAvfCounter("ahb_copy_flip_failure", ++gPixelAvfAhbCopyFlipFailureCount);
                return Error() << "AHB copy-flip setBuffer failed: " << ret.error();
            }
            logPixelAvfCounter("ahb_copy_flip_post", ++gPixelAvfAhbCopyFlipPostCount);
            return {};
        }

        std::unique_lock lk(mSurfaceMutex);

        Surface* surface = mNativeSurface.get();
        if (surface == nullptr) {
            // Surface not currently available but not necessarily an error
            // if, for example, the VmLauncherApp is not in the foreground.
            return {};
        }

        ANativeWindow* anw = surface->get();
        if (anw == nullptr) {
            return Error() << "Failed to get ANativeWindow";
        }

        if (ANativeWindow_unlockAndPost(anw) != 0) {
            return Error() << "Failed to unlock and post window";
        }
        logPixelAvfCounter("native_window_post", ++gPixelAvfNativeWindowPostCount);
        return {};
    }

    Result<void> setBuffer(AHardwareBuffer* ahb) {
        logPixelAvfCounter("ahb_set_buffer_attempt", ++gPixelAvfAhbSetBufferAttemptCount);
        std::lock_guard lk(mSurfaceMutex);
        if (auto ret = mAhbBridge.postLocked(ahb); !ret.ok()) {
            return ret;
        }
        logPixelAvfCounter("ahb_set_buffer_success", ++gPixelAvfAhbSetBufferSuccessCount);
        return {};
    }

    Result<void> copyShmToAhbBridge(int fd, uint32_t offset, uint32_t strideBytes,
                                    uint32_t width, uint32_t height, uint32_t fourcc) {
        logPixelAvfCounter("shm_to_ahb_attempt", ++gPixelAvfShmToAhbAttemptCount);
        if (fd < 0) {
            logPixelAvfCounter("shm_to_ahb_failure", ++gPixelAvfShmToAhbFailureCount);
            return Error() << "Invalid SHM descriptor";
        }
        if (width == 0 || height == 0 || strideBytes == 0) {
            logPixelAvfCounter("shm_to_ahb_failure", ++gPixelAvfShmToAhbFailureCount);
            return Error() << "Invalid SHM dimensions " << width << "x" << height
                           << " stride=" << strideBytes;
        }
        if (strideBytes < width * 4) {
            logPixelAvfCounter("shm_to_ahb_failure", ++gPixelAvfShmToAhbFailureCount);
            return Error() << "SHM stride is too small. stride=" << strideBytes
                           << " width=" << width;
        }

        const size_t visibleBytes = static_cast<size_t>(strideBytes) * (height - 1) +
                static_cast<size_t>(width) * 4;
        const size_t mapLength = static_cast<size_t>(offset) + visibleBytes;
        void* mapped = mmap(nullptr, mapLength, PROT_READ, MAP_SHARED, fd, 0);
        if (mapped == MAP_FAILED) {
            logPixelAvfCounter("shm_to_ahb_failure", ++gPixelAvfShmToAhbFailureCount);
            return Error() << "Failed to mmap SHM scanout fd=" << fd << " length=" << mapLength;
        }
        struct MappedRegion {
            void* ptr = nullptr;
            size_t len = 0;
            ~MappedRegion() {
                if (ptr != nullptr && ptr != MAP_FAILED) munmap(ptr, len);
            }
        } mappedRegion{mapped, mapLength};
        logPixelAvfCounter("shm_to_ahb_map", ++gPixelAvfShmToAhbMapCount);

        std::lock_guard lk(mSurfaceMutex);
        if (!mAhbBridge.isReadyLocked()) {
            ensureSurfaceControlLocked("copy_shm_to_ahb");
        }
        if (!mAhbBridge.isReadyLocked()) {
            logPixelAvfCounter("shm_to_ahb_failure", ++gPixelAvfShmToAhbFailureCount);
            LOG(WARNING) << "PixelAVFZeroCopy event=shm_to_ahb_not_ready surface=" << mName
                         << " surface_control=" << (mSurfaceControl != nullptr)
                         << " native_surface=" << (mNativeSurface != nullptr)
                         << " sc_supported=" << SurfaceControl::GetInstance().IsSupported();
            return Error() << "AHB bridge is not ready";
        }
        if (auto allocRet = ensureAhbCopyFlipBufferLocked(width, height); !allocRet.ok()) {
            logPixelAvfCounter("shm_to_ahb_failure", ++gPixelAvfShmToAhbFailureCount);
            return Error() << "Failed to allocate SHM-to-AHB buffer: " << allocRet.error();
        }

        void* rawPixels = nullptr;
        int status = AHardwareBuffer_lock(mAhbCopyFlipBuffer,
                                          AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
                                          -1 /* fence */, nullptr /* rect */, &rawPixels);
        if (status != 0 || rawPixels == nullptr) {
            logPixelAvfCounter("shm_to_ahb_failure", ++gPixelAvfShmToAhbFailureCount);
            return Error() << "SHM-to-AHB lock failed status=" << status;
        }

        AHardwareBuffer_Desc actualDesc{};
        AHardwareBuffer_describe(mAhbCopyFlipBuffer, &actualDesc);
        const uint32_t ahbStridePixels = actualDesc.stride == 0 ? width : actualDesc.stride;
        const size_t dstStrideBytes = static_cast<size_t>(ahbStridePixels) * 4;
        const auto* src = static_cast<const uint8_t*>(mapped) + offset;
        auto* dst = static_cast<uint8_t*>(rawPixels);
        const size_t copyBytesPerRow = static_cast<size_t>(width) * 4;
        for (uint32_t y = 0; y < height; ++y) {
            memcpy(dst + static_cast<size_t>(y) * dstStrideBytes,
                   src + static_cast<size_t>(y) * strideBytes,
                   copyBytesPerRow);
        }

        int releaseFence = -1;
        status = AHardwareBuffer_unlock(mAhbCopyFlipBuffer, &releaseFence);
        if (releaseFence >= 0) close(releaseFence);
        if (status != 0) {
            logPixelAvfCounter("shm_to_ahb_failure", ++gPixelAvfShmToAhbFailureCount);
            return Error() << "SHM-to-AHB unlock failed status=" << status;
        }
        if (auto postRet = mAhbBridge.postLocked(mAhbCopyFlipBuffer); !postRet.ok()) {
            logPixelAvfCounter("shm_to_ahb_failure", ++gPixelAvfShmToAhbFailureCount);
            return postRet;
        }
        logPixelAvfCounter("shm_to_ahb_post", ++gPixelAvfShmToAhbPostCount);
        LOG(INFO) << "PixelAVFZeroCopy event=shm_to_ahb_post_detail surface=" << mName
                  << " fd=" << fd << " offset=" << offset << " shm_stride=" << strideBytes
                  << " ahb_stride=" << ahbStridePixels << " width=" << width
                  << " height=" << height << " fourcc=" << fourcc
                  << " format=" << actualDesc.format;
        return {};
    }

    Result<void> replayLastFrameViaAhbBridge(const char* phase) {
        if (!isPixelAvfAhbCopyFlipEnabled()) {
            return {};
        }

        std::unique_lock lk(mSurfaceMutex);
        if (!mAhbBridge.isReadyLocked()) {
            return Error() << "AHB bridge is not ready";
        }
        if (!mRequestedSurfaceDimensions) {
            return Error() << "Surface dimension is not configured yet";
        }
        if (mLastBuffer.bits == nullptr) {
            return Error() << "Last frame is not available";
        }

        const auto& dims = *mRequestedSurfaceDimensions;
        if (auto ret = ensureAhbCopyFlipBufferLocked(dims.width, dims.height); !ret.ok()) {
            return Error() << "Failed to allocate replay AHB: " << ret.error();
        }

        void* rawPixels = nullptr;
        int status = AHardwareBuffer_lock(mAhbCopyFlipBuffer, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
                                          -1 /* fence */, nullptr /* rect */, &rawPixels);
        if (status != 0 || rawPixels == nullptr) {
            return Error() << "AHB replay lock failed status=" << status;
        }

        AHardwareBuffer_Desc actualDesc{};
        AHardwareBuffer_describe(mAhbCopyFlipBuffer, &actualDesc);
        ANativeWindow_Buffer replayBuffer{
                .width = static_cast<int32_t>(dims.width),
                .height = static_cast<int32_t>(dims.height),
                .stride = static_cast<int32_t>(actualDesc.stride == 0 ? dims.width
                                                                      : actualDesc.stride),
                .format = kFormat,
                .bits = rawPixels,
        };
        auto copyRet = copyBuffer(mLastBuffer, replayBuffer);
        int releaseFence = -1;
        status = AHardwareBuffer_unlock(mAhbCopyFlipBuffer, &releaseFence);
        if (releaseFence >= 0) close(releaseFence);
        if (!copyRet.ok()) {
            return Error() << "Failed to copy replay frame: " << copyRet.error();
        }
        if (status != 0) {
            return Error() << "AHB replay unlock failed status=" << status;
        }
        if (auto ret = mAhbBridge.postLocked(mAhbCopyFlipBuffer); !ret.ok()) {
            return ret;
        }
        logPixelAvfCounter("ahb_copy_flip_replay_post", ++gPixelAvfAhbCopyFlipReplayCount);
        LOG(INFO) << "PixelAVFZeroCopy event=ahb_copy_flip_replay_post_detail phase=" << phase
                  << " width=" << dims.width << " height=" << dims.height
                  << " stride=" << replayBuffer.stride;
        return {};
    }

    // Saves the last frame drawn
    Result<void> saveFrame() {
        std::unique_lock lk(mSurfaceMutex);
        if (auto ret = copyBuffer(mLastBuffer, mSavedFrameBuffer); !ret.ok()) {
            return Error() << "Failed to copy frame: " << ret.error();
        }
        return {};
    }

    // Draws the saved frame
    Result<void> drawSavedFrame() {
        std::unique_lock lk(mSurfaceMutex);
        Surface* surface = mNativeSurface.get();
        if (surface == nullptr) {
            return Error() << "Surface not ready";
        }

        ANativeWindow* anw = surface->get();
        if (anw == nullptr) {
            return Error() << "Failed to get ANativeWindow";
        }

        // TODO: dedup this and the one in lock(...)
        if (mNativeSurfaceNeedsConfiguring) {
            if (!mRequestedSurfaceDimensions) {
                return Error() << "Surface dimension is not configured yet!";
            }
            const auto& dims = *mRequestedSurfaceDimensions;

            // Ensure locked buffers have our desired format.
            if (ANativeWindow_setBuffersGeometry(anw, dims.width, dims.height, kFormat) != 0) {
                return Error() << "Failed to set buffer geometry.";
            }

            mNativeSurfaceNeedsConfiguring = false;
        }

        ANativeWindow_Buffer buf;
        if (ANativeWindow_lock(anw, &buf, nullptr) != 0) {
            return Error() << "Failed to lock window";
        }

        if (auto ret = copyBuffer(mSavedFrameBuffer, buf); !ret.ok()) {
            return Error() << "Failed to copy frame: " << ret.error();
        }

        if (ANativeWindow_unlockAndPost(anw) != 0) {
            return Error() << "Failed to unlock and post window";
        }
        return {};
    }

    Result<void> drawSyntheticAhbBridgeFrame(const char* phase) {
        if (!isPixelAvfSyntheticAhbBridgeEnabled()) {
            return {};
        }
        logPixelAvfCounter("synthetic_ahb_bridge_attempt",
                           ++gPixelAvfSyntheticAhbAttemptCount);

        Rect dims;
        AHardwareBuffer* buffer = nullptr;
        {
            std::lock_guard lk(mSurfaceMutex);
            if (!mAhbBridge.isReadyLocked()) {
                ensureSurfaceControlLocked(phase);
            }
            if (!mAhbBridge.isReadyLocked()) {
                mSyntheticAhbBridgePending = true;
                logPixelAvfCounter("synthetic_ahb_pending_surface",
                                   ++gPixelAvfSyntheticAhbPendingSurfaceCount);
                LOG(WARNING) << "PixelAVFZeroCopy event=synthetic_ahb_not_ready surface=" << mName
                             << " phase=" << phase
                             << " surface_control=" << (mSurfaceControl != nullptr)
                             << " native_surface=" << (mNativeSurface != nullptr)
                             << " sc_supported=" << SurfaceControl::GetInstance().IsSupported();
                return Error() << "SurfaceControl is not ready";
            }
            mSyntheticAhbBridgePending = false;
            dims = mRequestedSurfaceDimensions.value_or(Rect{.width = 640, .height = 360});
            if (dims.width == 0 || dims.height == 0) {
                dims = Rect{.width = 640, .height = 360};
            }
            if (mSyntheticAhbBuffer == nullptr || mSyntheticAhbWidth != dims.width ||
                mSyntheticAhbHeight != dims.height) {
                releaseSyntheticAhbBufferLocked();
                AHardwareBuffer_Desc desc = {
                        .width = dims.width,
                        .height = dims.height,
                        .layers = 1,
                        .format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
                        .usage = AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN |
                                AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                                AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY,
                        .stride = 0,
                        .rfu0 = 0,
                        .rfu1 = 0,
                };
                AHardwareBuffer* allocated = nullptr;
                int status = AHardwareBuffer_allocate(&desc, &allocated);
                if (status != 0 || allocated == nullptr) {
                    logPixelAvfCounter("synthetic_ahb_bridge_failure",
                                       ++gPixelAvfSyntheticAhbFailureCount);
                    return Error() << "AHardwareBuffer_allocate failed status=" << status;
                }
                mSyntheticAhbBuffer = allocated;
                mSyntheticAhbWidth = dims.width;
                mSyntheticAhbHeight = dims.height;
                logPixelAvfCounter("synthetic_ahb_allocate", ++gPixelAvfSyntheticAhbAllocateCount);
            }
            AHardwareBuffer_acquire(mSyntheticAhbBuffer);
            buffer = mSyntheticAhbBuffer;
        }

        AHardwareBuffer_Desc actualDesc{};
        AHardwareBuffer_describe(buffer, &actualDesc);
        void* rawPixels = nullptr;
        int status = AHardwareBuffer_lock(buffer, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
                                          -1 /* fence */, nullptr /* rect */, &rawPixels);
        if (status != 0 || rawPixels == nullptr) {
            AHardwareBuffer_release(buffer);
            logPixelAvfCounter("synthetic_ahb_bridge_failure", ++gPixelAvfSyntheticAhbFailureCount);
            return Error() << "AHardwareBuffer_lock failed status=" << status;
        }

        const uint64_t serial = ++gPixelAvfSyntheticAhbSerial;
        auto* pixels = static_cast<uint8_t*>(rawPixels);
        const uint32_t stride = actualDesc.stride == 0 ? dims.width : actualDesc.stride;
        for (uint32_t y = 0; y < dims.height; ++y) {
            uint8_t* row = pixels + y * stride * 4;
            for (uint32_t x = 0; x < dims.width; ++x) {
                const uint8_t r = static_cast<uint8_t>((x + serial * 17) & 0xff);
                const uint8_t g = static_cast<uint8_t>((y + serial * 29) & 0xff);
                const uint8_t b = static_cast<uint8_t>(((x ^ y) + serial * 11) & 0xff);
                row[x * 4 + 0] = r;
                row[x * 4 + 1] = g;
                row[x * 4 + 2] = b;
                row[x * 4 + 3] = 0xff;
            }
        }
        int releaseFence = -1;
        status = AHardwareBuffer_unlock(buffer, &releaseFence);
        if (releaseFence >= 0) close(releaseFence);
        if (status != 0) {
            AHardwareBuffer_release(buffer);
            logPixelAvfCounter("synthetic_ahb_bridge_failure", ++gPixelAvfSyntheticAhbFailureCount);
            return Error() << "AHardwareBuffer_unlock failed status=" << status;
        }

        auto ret = setBuffer(buffer);
        AHardwareBuffer_release(buffer);
        if (!ret.ok()) {
            logPixelAvfCounter("synthetic_ahb_bridge_failure", ++gPixelAvfSyntheticAhbFailureCount);
            return Error() << "Synthetic AHB setBuffer failed: " << ret.error();
        }
        logPixelAvfCounter("synthetic_ahb_flip", ++gPixelAvfSyntheticAhbFlipCount);
        LOG(INFO) << "PixelAVFZeroCopy event=synthetic_ahb_bridge_flip phase=" << phase
                  << " serial=" << serial << " width=" << dims.width << " height=" << dims.height
                  << " stride=" << stride << " format=" << actualDesc.format;
        return {};
    }

    const std::string& name() const { return mName; }

private:
    // Note: crosvm always uses BGRA8888 or BGRX8888. See devices/src/virtio/gpu/mod.rs in
    // crosvm where the SetScanoutBlob command is handled. Let's use BGRA not BGRX with a hope
    // that we will need alpha blending for the cursor surface.
    static constexpr const int kFormat = HAL_PIXEL_FORMAT_BGRA_8888;

    std::string mName;
    PixelAvfAhbBridge mAhbBridge;

    std::mutex mSurfaceMutex;
    std::unique_ptr<Surface> mNativeSurface;
    ASurfaceControl* mSurfaceControl = nullptr;
    std::condition_variable mNativeSurfaceReady;
    bool mNativeSurfaceNeedsConfiguring = true;

    // Buffer which crosvm uses when in background. This is just to not fail crosvm even when
    // Android-side Surface doesn't exist. The content drawn here is never displayed on the physical
    // screen.
    SinkANativeWindow_Buffer mSinkBuffer;

    // Buffer which is currently allocated for crosvm to draw onto. This holds the last frame. This
    // is what gets displayed on the physical screen.
    ANativeWindow_Buffer mLastBuffer;

    // Copy of mLastBuffer made by the call saveFrameForSurface. This holds the last good (i.e.
    // non-blank) frame before the VM goes background. When the VM is brought up to foreground,
    // this is drawn to the physical screen until the VM starts to emit actual frames.
    SinkANativeWindow_Buffer mSavedFrameBuffer;

    struct Rect {
        uint32_t width = 0;
        uint32_t height = 0;
    };
    std::optional<Rect> mRequestedSurfaceDimensions;
    bool mSyntheticAhbBridgePending = false;

    void releaseSyntheticAhbBufferLocked() {
        if (mSyntheticAhbBuffer != nullptr) {
            AHardwareBuffer_release(mSyntheticAhbBuffer);
            mSyntheticAhbBuffer = nullptr;
        }
        mSyntheticAhbWidth = 0;
        mSyntheticAhbHeight = 0;
    }

    Result<void> ensureAhbCopyFlipBufferLocked(uint32_t width, uint32_t height) {
        if (width == 0 || height == 0) {
            return Error() << "invalid AHB copy-flip size " << width << "x" << height;
        }
        if (mAhbCopyFlipBuffer != nullptr && mAhbCopyFlipWidth == width &&
            mAhbCopyFlipHeight == height) {
            return {};
        }
        releaseAhbCopyFlipBufferLocked();
        AHardwareBuffer_Desc desc = {
                .width = width,
                .height = height,
                .layers = 1,
                .format = static_cast<uint32_t>(kFormat),
                .usage = AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN |
                        AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                        AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY,
                .stride = 0,
                .rfu0 = 0,
                .rfu1 = 0,
        };
        AHardwareBuffer* allocated = nullptr;
        int status = AHardwareBuffer_allocate(&desc, &allocated);
        if (status != 0 || allocated == nullptr) {
            return Error() << "AHB copy-flip allocate failed status=" << status;
        }
        mAhbCopyFlipBuffer = allocated;
        mAhbCopyFlipWidth = width;
        mAhbCopyFlipHeight = height;
        logPixelAvfCounter("ahb_copy_flip_allocate", ++gPixelAvfAhbCopyFlipAllocateCount);
        LOG(INFO) << "PixelAVFZeroCopy event=ahb_copy_flip_allocate_detail width=" << width
                  << " height=" << height << " format=" << kFormat;
        return {};
    }

    void releaseAhbCopyFlipBufferLocked() {
        if (mAhbCopyFlipBuffer != nullptr) {
            if (mAhbCopyFlipLocked) {
                int releaseFence = -1;
                int status = AHardwareBuffer_unlock(mAhbCopyFlipBuffer, &releaseFence);
                if (releaseFence >= 0) close(releaseFence);
                if (status != 0) {
                    LOG(WARNING) << "PixelAVFZeroCopy event=ahb_copy_flip_unlock_on_release_failed status="
                                 << status;
                }
                mAhbCopyFlipLocked = false;
            }
            AHardwareBuffer_release(mAhbCopyFlipBuffer);
            mAhbCopyFlipBuffer = nullptr;
        }
        mAhbCopyFlipWidth = 0;
        mAhbCopyFlipHeight = 0;
        mAhbCopyFlipNativeBuffer = ANativeWindow_Buffer{};
    }

    AHardwareBuffer* mSyntheticAhbBuffer = nullptr;
    uint32_t mSyntheticAhbWidth = 0;
    uint32_t mSyntheticAhbHeight = 0;

    AHardwareBuffer* mAhbCopyFlipBuffer = nullptr;
    uint32_t mAhbCopyFlipWidth = 0;
    uint32_t mAhbCopyFlipHeight = 0;
    bool mAhbCopyFlipLocked = false;
    ANativeWindow_Buffer mAhbCopyFlipNativeBuffer{};
};

class DisplayService : public BnCrosvmAndroidDisplayService {
public:
    DisplayService() = default;
    virtual ~DisplayService() = default;

    ndk::ScopedAStatus setSurface(const Surface& surface, bool forCursor) override {
        getSurface(forCursor).setNativeSurface(surface);
        return ::ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus removeSurface(bool forCursor) override {
        getSurface(forCursor).removeSurface();
        return ::ndk::ScopedAStatus::ok();
    }

    ndk::ScopedFileDescriptor& getCursorStream() { return mCursorStream; }
    ndk::ScopedAStatus setCursorStream(const ndk::ScopedFileDescriptor& in_stream) {
        mCursorStream = ndk::ScopedFileDescriptor(dup(in_stream.get()));
        return ::ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus saveFrameForSurface(bool forCursor) override {
        if (auto ret = getSurface(forCursor).saveFrame(); !ret.ok()) {
            std::string msg = std::format("Failed to save frame: {}", ret.error().message());
            return ::ndk::ScopedAStatus(
                    AStatus_fromServiceSpecificErrorWithMessage(-1, msg.c_str()));
        }
        return ::ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus drawSavedFrameForSurface(bool forCursor) override {
        if (auto ret = getSurface(forCursor).drawSavedFrame(); !ret.ok()) {
            std::string msg = std::format("Failed to draw saved frame: {}", ret.error().message());
            return ::ndk::ScopedAStatus(
                    AStatus_fromServiceSpecificErrorWithMessage(-1, msg.c_str()));
        }
        return ::ndk::ScopedAStatus::ok();
    }

    AndroidDisplaySurface& getSurface(bool forCursor) {
        if (forCursor) {
            return mCursor;
        } else {
            return mScanout;
        }
    }

private:
    AndroidDisplaySurface mScanout{"scanout"};
    AndroidDisplaySurface mCursor{"cursor"};
    ndk::ScopedFileDescriptor mCursorStream;
};

} // namespace

typedef void (*ErrorCallback)(const char* message);

struct AndroidDisplayContext {
    std::shared_ptr<IVirtualizationServiceInternal> virt_service;
    std::shared_ptr<DisplayService> disp_service;
    ErrorCallback error_callback;

    AndroidDisplayContext(ErrorCallback cb) : error_callback(cb) {
        auto disp_service = ::ndk::SharedRefBase::make<DisplayService>();

        // Creates DisplayService and register it to the virtualizationservice. This is needed
        // because this code is executed inside of crosvm which runs as an app. Apps are not allowed
        // to register a service to the service manager.
        auto virt_service = IVirtualizationServiceInternal::fromBinder(ndk::SpAIBinder(
                AServiceManager_waitForService("android.system.virtualizationservice")));
        if (virt_service == nullptr) {
            errorf("Failed to find virtualization service");
            return;
        }
        auto status = virt_service->setDisplayService(disp_service->asBinder());
        if (!status.isOk()) {
            errorf("Failed to register display service");
            return;
        }

        this->virt_service = virt_service;
        this->disp_service = disp_service;
        ABinderProcess_startThreadPool();
    }

    ~AndroidDisplayContext() {
        if (virt_service == nullptr) {
            errorf("Not connected to virtualization service");
            return;
        }
        auto status = this->virt_service->clearDisplayService();
        if (!status.isOk()) {
            errorf("Failed to clear display service");
        }
    }

    void errorf(const char* format, ...) {
        char buffer[1024];

        va_list vararg;
        va_start(vararg, format);
        vsnprintf(buffer, sizeof(buffer), format, vararg);
        va_end(vararg);

        error_callback(buffer);
    }
};

extern "C" struct AndroidDisplayContext* create_android_display_context(
        const char*, ErrorCallback error_callback) {
    return new AndroidDisplayContext(error_callback);
}

extern "C" void destroy_android_display_context(struct AndroidDisplayContext* ctx) {
    delete ctx;
}

extern "C" AndroidDisplaySurface* create_android_surface(struct AndroidDisplayContext* ctx,
                                                         uint32_t width, uint32_t height,
                                                         bool forCursor) {
    if (ctx->disp_service == nullptr) {
        ctx->errorf("Display service was not created");
        return nullptr;
    }

    AndroidDisplaySurface& surface = ctx->disp_service->getSurface(forCursor);
    if (auto ret = surface.configure(width, height); !ret.ok()) {
        ctx->errorf("Failed to configure surface %s: %s", surface.name().c_str(),
                    ret.error().message().c_str());
    }

    // TODO(b/332785161): if we know that surface can get destroyed dynamically while VM is running,
    // consider calling ANativeWindow_acquire here and _release in destroy_android_surface, so that
    // crosvm doesn't hold a dangling pointer.
    return &surface;
}

extern "C" void destroy_android_surface(struct AndroidDisplayContext*, ANativeWindow*) {
    // NOT IMPLEMENTED
}

extern "C" bool get_android_surface_buffer(struct AndroidDisplayContext* ctx,
                                           AndroidDisplaySurface* surface,
                                           ANativeWindow_Buffer* out_buffer) {
    if (out_buffer == nullptr) {
        ctx->errorf("out_buffer is null");
        return false;
    }

    if (surface == nullptr) {
        ctx->errorf("Invalid AndroidDisplaySurface provided");
        return false;
    }

    auto ret = surface->lock(out_buffer);
    if (!ret.ok()) {
        ctx->errorf("Failed to lock surface %s: %s", surface->name().c_str(),
                    ret.error().message().c_str());
        return false;
    }

    return true;
}

extern "C" void set_android_surface_position(struct AndroidDisplayContext* ctx, uint32_t x,
                                             uint32_t y) {
    if (ctx->disp_service == nullptr) {
        ctx->errorf("Display service was not created");
        return;
    }
    auto fd = ctx->disp_service->getCursorStream().get();
    if (fd == -1) {
        ctx->errorf("Invalid fd");
        return;
    }
    uint32_t pos[] = {x, y};
    write(fd, pos, sizeof(pos));
}

extern "C" void post_android_surface_buffer(struct AndroidDisplayContext* ctx,
                                            AndroidDisplaySurface* surface) {
    if (surface == nullptr) {
        ctx->errorf("Invalid AndroidDisplaySurface provided");
        return;
    }

    auto ret = surface->unlockAndPost();
    if (!ret.ok()) {
        ctx->errorf("Failed to unlock and post for surface %s: %s", surface->name().c_str(),
                    ret.error().message().c_str());
    }
    return;
}

extern "C" void android_display_flip_to(struct AndroidDisplayContext* ctx,
                                        AndroidDisplaySurface* surface, int64_t rawHandle) {
    logPixelAvfCounter("android_display_flip_to", ++gPixelAvfFlipToCount);
    AHardwareBuffer* ahb = static_cast<AHardwareBuffer*>(reinterpret_cast<void*>(rawHandle));
    LOG(INFO) << "PixelAVFZeroCopy event=android_display_flip_to_detail surface="
              << (surface != nullptr ? surface->name() : std::string("<null>"))
              << " raw_handle=" << rawHandle
              << " ahb=" << ahb;
    if (surface == nullptr) {
        if (ctx != nullptr) ctx->errorf("Invalid AndroidDisplaySurface provided");
        return;
    }
    auto ret = surface->setBuffer(ahb);
    if (!ret.ok()) {
        ctx->errorf("Failed to set buffer %s: %s", surface->name().c_str(),
                    ret.error().message().c_str());
    }
    return;
}

extern "C" bool android_display_copy_shm_to_ahb_bridge(struct AndroidDisplayContext* ctx,
                                                       AndroidDisplaySurface* surface, int fd,
                                                       uint32_t offset, uint32_t stride,
                                                       uint32_t width, uint32_t height,
                                                       uint32_t fourcc) {
    if (surface == nullptr) {
        if (ctx != nullptr) ctx->errorf("Invalid AndroidDisplaySurface provided");
        return false;
    }
    auto ret = surface->copyShmToAhbBridge(fd, offset, stride, width, height, fourcc);
    if (!ret.ok()) {
        if (ctx != nullptr) {
            ctx->errorf("Failed SHM-to-AHB bridge for surface %s: %s", surface->name().c_str(),
                        ret.error().message().c_str());
        }
        return false;
    }
    return true;
}
