// SPDX-FileCopyrightText: Copyright 2027 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// libusb's own WinUSB enumeration, run from two threads against a made-up PC with one USB root hub.
// SDL's controller driver and the Joy-Con scan share a libusb context and enumerate like this.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libusbi.h"
#include "os/windows_common.h"

static char* HookedStrdup(const char* text);
static void HookedFree(void* memory);
static HANDLE WINAPI FakeCreateFile(LPCSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES security,
                                    DWORD disposition, DWORD flags, HANDLE file);
static BOOL WINAPI FakeDeviceIoControl(HANDLE device, DWORD code, LPVOID in, DWORD in_size, LPVOID out,
                                       DWORD out_size, LPDWORD returned, LPOVERLAPPED overlapped);
static BOOL WINAPI FakeCloseHandle(HANDLE handle);

#undef _strdup
#undef CreateFileA
#define _strdup HookedStrdup
#define free HookedFree
#define CreateFileA FakeCreateFile
#define DeviceIoControl FakeDeviceIoControl
#define CloseHandle FakeCloseHandle
#include "os/windows_winusb.c"
#undef _strdup
#undef free
#undef CreateFileA
#undef DeviceIoControl
#undef CloseHandle

#define HUB_ID "USB\\ROOT_HUB30\\TEST"
#define OTHER_HUB_ID "USB\\ROOT_HUB30\\NEXT"
#define HUB_PATH "\\\\?\\USB#ROOT_HUB30#TEST"
#define HUB_DEVINST 42
#define FAKE_HANDLE ((HANDLE)(ULONG_PTR)0x1234)

enum Pause {
    PauseNever,
    PauseBeforeName, // The hub's device exists and has no name yet
    PauseInDestroy,  // The hub's last reference is gone and its device is being freed
};

static const char* hub_id = HUB_ID;
static enum Pause pause_at;
static DWORD paused_thread;
static HANDLE paused;
static HANDLE other_done;

static void PauseHere(void) {
    pause_at = PauseNever;
    SetEvent(paused);
    WaitForSingleObject(other_done, 5000);
}

static char* HookedStrdup(const char* text) {
    if (pause_at == PauseBeforeName && GetCurrentThreadId() == paused_thread &&
        strcmp(text, HUB_ID) == 0) {
        PauseHere();
    }
    return _strdup(text);
}

static void HookedFree(void* memory) {
    const bool pausing = pause_at == PauseInDestroy && GetCurrentThreadId() == paused_thread &&
                         memory != NULL && _msize(memory) == sizeof(HUB_ID) &&
                         memcmp(memory, HUB_ID, sizeof(HUB_ID)) == 0;
    free(memory);
    if (pausing) {
        PauseHere();
    }
}

static HANDLE WINAPI FakeCreateFile(LPCSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES security,
                                    DWORD disposition, DWORD flags, HANDLE file) {
    (void)path, (void)access, (void)share, (void)security, (void)disposition, (void)flags, (void)file;
    return FAKE_HANDLE;
}

static BOOL WINAPI FakeCloseHandle(HANDLE handle) {
    return handle == FAKE_HANDLE ? TRUE : CloseHandle(handle);
}

static BOOL WINAPI FakeDeviceIoControl(HANDLE device, DWORD code, LPVOID in, DWORD in_size, LPVOID out,
                                       DWORD out_size, LPDWORD returned, LPOVERLAPPED overlapped) {
    (void)device, (void)in, (void)in_size, (void)overlapped;
    if (code != IOCTL_USB_GET_NODE_INFORMATION) {
        SetLastError(ERROR_NOT_SUPPORTED);
        return FALSE;
    }
    memset(out, 0, out_size);
    ((USB_NODE_INFORMATION*)out)->u.HubInformation.HubDescriptor.bNumberOfPorts = 1;
    *returned = out_size;
    return TRUE;
}

static CONFIGRET WINAPI FakeGetParent(PDEVINST parent, DEVINST device, ULONG flags) {
    (void)parent, (void)device, (void)flags;
    return CR_SUCCESS + 1;
}

static HDEVINFO WINAPI FakeGetClassDevs(LPCGUID guid, PCSTR enumerator, HWND parent, DWORD flags) {
    (void)guid, (void)enumerator, (void)parent, (void)flags;
    return FAKE_HANDLE;
}

static BOOL WINAPI FakeDestroyDeviceInfoList(HDEVINFO info) {
    (void)info;
    return TRUE;
}

static BOOL WINAPI FakeEnumDeviceInfo(HDEVINFO info, DWORD index, PSP_DEVINFO_DATA data) {
    (void)info;
    if (index != 0) {
        SetLastError(ERROR_NO_MORE_ITEMS);
        return FALSE;
    }
    memset(&data->ClassGuid, 0, sizeof(data->ClassGuid));
    data->DevInst = HUB_DEVINST;
    return TRUE;
}

static BOOL WINAPI FakeEnumDeviceInterfaces(HDEVINFO info, PSP_DEVINFO_DATA device, const GUID* guid,
                                            DWORD index, PSP_DEVICE_INTERFACE_DATA data) {
    (void)info, (void)device, (void)data;
    if (index != 0 || !IsEqualGUID(guid, &GUID_DEVINTERFACE_USB_HUB)) {
        SetLastError(ERROR_NO_MORE_ITEMS);
        return FALSE;
    }
    return TRUE;
}

static BOOL WINAPI FakeGetDeviceInterfaceDetail(HDEVINFO info, PSP_DEVICE_INTERFACE_DATA data,
                                                PSP_DEVICE_INTERFACE_DETAIL_DATA_A detail, DWORD size,
                                                PDWORD required, PSP_DEVINFO_DATA device) {
    const DWORD needed = offsetof(SP_DEVICE_INTERFACE_DETAIL_DATA_A, DevicePath) + sizeof(HUB_PATH);
    (void)info, (void)data, (void)device;
    if (required != NULL) {
        *required = needed;
    }
    if (size < needed) {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    memcpy(detail->DevicePath, HUB_PATH, sizeof(HUB_PATH));
    return TRUE;
}

static BOOL WINAPI FakeGetDeviceInstanceId(HDEVINFO info, PSP_DEVINFO_DATA device, PCSTR id, DWORD size,
                                           PDWORD required) {
    (void)info, (void)device, (void)required;
    return strcpy_s((char*)id, size, hub_id) == 0;
}

static BOOL WINAPI FakeGetDeviceRegistryProperty(HDEVINFO info, PSP_DEVINFO_DATA device, DWORD property,
                                                 PDWORD type, PBYTE buffer, DWORD size, PDWORD required) {
    (void)info, (void)device, (void)type, (void)required;
    if (property == SPDRP_ENUMERATOR_NAME) {
        return strcpy_s((char*)buffer, size, "USB") == 0;
    }
    SetLastError(property == SPDRP_DRIVER ? ERROR_INSUFFICIENT_BUFFER : ERROR_INVALID_DATA);
    return FALSE;
}

static HKEY WINAPI FakeOpenDevRegKey(HDEVINFO info, PSP_DEVINFO_DATA device, DWORD scope, DWORD profile,
                                     DWORD type, REGSAM access) {
    (void)info, (void)device, (void)scope, (void)profile, (void)type, (void)access;
    return INVALID_HANDLE_VALUE;
}

static void InstallFakes(void) {
    CM_Get_Parent = FakeGetParent;
    pSetupDiGetClassDevsA = FakeGetClassDevs;
    pSetupDiDestroyDeviceInfoList = FakeDestroyDeviceInfoList;
    pSetupDiEnumDeviceInfo = FakeEnumDeviceInfo;
    pSetupDiEnumDeviceInterfaces = FakeEnumDeviceInterfaces;
    pSetupDiGetDeviceInterfaceDetailA = FakeGetDeviceInterfaceDetail;
    pSetupDiGetDeviceInstanceIdA = FakeGetDeviceInstanceId;
    pSetupDiGetDeviceRegistryPropertyA = FakeGetDeviceRegistryProperty;
    pSetupDiOpenDevRegKey = FakeOpenDevRegKey;
}

static int failures;

static void Check(bool passed, const char* what) {
    if (!passed) {
        ++failures;
        printf("FAILED: %s\n", what);
        fflush(stdout);
    }
}

/// As SDL's hid_enumerate: lists the devices, reads them and lets them go.
static void Enumerate(libusb_context* ctx) {
    libusb_device** devices = NULL;
    const ssize_t count = libusb_get_device_list(ctx, &devices);
    Check(count == 1, "the hub is listed once");
    if (count < 0) {
        return;
    }
    for (ssize_t i = 0; i < count; ++i) {
        struct libusb_device_descriptor descriptor;
        Check(libusb_get_device_descriptor(devices[i], &descriptor) == 0 &&
                  descriptor.bDeviceClass == LIBUSB_CLASS_HUB,
              "the hub has its descriptor");
    }
    libusb_free_device_list(devices, 1);
}

static DWORD WINAPI EnumerateOnce(LPVOID ctx) {
    Enumerate(ctx);
    return 0;
}

static DWORD WINAPI EnumerateOften(LPVOID ctx) {
    for (int i = 0; i < 20000; ++i) {
        Enumerate(ctx);
    }
    return 0;
}

static void EnumerateDuring(libusb_context* ctx, enum Pause where, const char* name) {
    printf("%s\n", name);
    fflush(stdout);
    ResetEvent(paused);
    ResetEvent(other_done);
    HANDLE thread = CreateThread(NULL, 0, EnumerateOnce, ctx, CREATE_SUSPENDED, &paused_thread);
    pause_at = where;
    ResumeThread(thread);
    const HANDLE first[] = {paused, thread};
    Check(WaitForMultipleObjects(2, first, FALSE, INFINITE) == WAIT_OBJECT_0,
          "the first thread came to its pause");
    Enumerate(ctx);
    SetEvent(other_done);
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
}

/// Windows gives a device number to another device once the first is unplugged.
static void ReplaceWhileListed(libusb_context* ctx) {
    printf("Another device takes the number of one that is still listed\n");
    fflush(stdout);
    libusb_device** devices = NULL;
    Check(libusb_get_device_list(ctx, &devices) == 1, "the first hub is listed");
    hub_id = OTHER_HUB_ID;
    Enumerate(ctx);
    libusb_free_device_list(devices, 1);
    Enumerate(ctx);
    hub_id = HUB_ID;
    Enumerate(ctx);
}

int main(void) {
    libusb_context* ctx = NULL;
    HANDLE threads[2];
    if (libusb_init(&ctx) != 0) {
        printf("FAILED: libusb_init\n");
        return 1;
    }
    InstallFakes();
    paused = CreateEventA(NULL, TRUE, FALSE, NULL);
    other_done = CreateEventA(NULL, TRUE, FALSE, NULL);

    Enumerate(ctx);
    EnumerateDuring(ctx, PauseBeforeName, "A second scan while a new device has no name yet");
    EnumerateDuring(ctx, PauseInDestroy, "A second scan while a device is being freed");

    ReplaceWhileListed(ctx);

    printf("Two threads that keep scanning\n");
    fflush(stdout);
    for (int i = 0; i < 2; ++i) {
        threads[i] = CreateThread(NULL, 0, EnumerateOften, ctx, 0, NULL);
    }
    WaitForMultipleObjects(2, threads, TRUE, INFINITE);
    CloseHandle(threads[0]);
    CloseHandle(threads[1]);

    Check(list_empty(&ctx->usb_devs), "no device is left in the context");
    libusb_exit(ctx);
    CloseHandle(paused);
    CloseHandle(other_done);
    printf(failures == 0 ? "All tests passed\n" : "%d checks failed\n", failures);
    return failures != 0;
}
