/*
 * Copyright 2025 The Android Open Source Project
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

#pragma once

#include <stdint.h>

extern "C" {

typedef struct ASurfaceControl ASurfaceControl;
typedef struct ASurfaceTransaction ASurfaceTransaction;
typedef struct ANativeWindow ANativeWindow;
typedef struct AHardwareBuffer AHardwareBuffer;

enum ASurfaceTransactionVisibility : int8_t {
    ASURFACE_TRANSACTION_VISIBILITY_HIDE = 0,
    ASURFACE_TRANSACTION_VISIBILITY_SHOW = 1,
};

using pASurfaceControl_createFromWindow = ASurfaceControl* (*)(ANativeWindow * window,
                                                               const char* debug_name);

using pASurfaceControl_release = void (*)(ASurfaceControl* surface_control);

using pASurfaceTransaction_create = ASurfaceTransaction* (*)(void);

using ASurfaceTransaction_OnBufferRelease = void (*)(void* context, int release_fence_fd);

using pASurfaceTransaction_setBuffer = void (*)(ASurfaceTransaction* transaction,
                                                ASurfaceControl* surface_control,
                                                AHardwareBuffer* buffer, int32_t acquire_fence_fd);

using pASurfaceTransaction_setBufferWithRelease =
        void (*)(ASurfaceTransaction* transaction, ASurfaceControl* surface_control,
                 AHardwareBuffer* buffer, int32_t acquire_fence_fd, void* context,
                 ASurfaceTransaction_OnBufferRelease func);

using pASurfaceTransaction_setVisibility = void (*)(ASurfaceTransaction* transaction,
                                                    ASurfaceControl* surface_control,
                                                    enum ASurfaceTransactionVisibility visibility);

using pASurfaceTransaction_setZOrder = void (*)(ASurfaceTransaction* transaction,
                                                ASurfaceControl* surface_control, int32_t z_order);

using pASurfaceTransaction_apply = void (*)(ASurfaceTransaction* transaction);

using pASurfaceTransaction_delete = void (*)(ASurfaceTransaction* transaction);

} // extern "C"