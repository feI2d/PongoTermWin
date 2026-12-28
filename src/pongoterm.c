/*
 * pongoOS - https://checkra.in
 *
 * Copyright (C) 2019-2021 checkra1n team
 *
 * This file is part of pongoOS.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 *
 */
// Native Windows port of checkra1n/PongoOS scripts/pongoterm.c
// Upstream 4c9b7541629234147fcc778f0ce4162482aaccef
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <winsock2.h>
#include <windows.h>
#include <process.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <libusb.h>

#define LOG(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while(0)
#define ERR LOG
#define PONGO_USB_VENDOR 0x05ac
#define PONGO_USB_PRODUCT 0x4141
#define CMD_LEN_MAX 512
#define UPLOADSZ_MAX (1024 * 1024 * 128)
#define USB_RET_SUCCESS LIBUSB_SUCCESS
#define IO_ERROR (-200)
#define END_SESSION 1
#define INPUT_MAX 8192
static bool gBlockIO = true;
static volatile LONG stopping;
static libusb_context *ctx;

static BOOL WINAPI on_break(DWORD kind)
{
    if (kind != CTRL_C_EVENT && kind != CTRL_BREAK_EVENT) return FALSE;
    InterlockedExchange(&stopping, 1);
    return TRUE;
}

// Windows builds of libusb need not support hotplug events. Compare device
// identity while connected, so a second board never inherits pending input.
static int find_device(libusb_device *current, libusb_device **found)
{
    libusb_device **list = NULL;
    ssize_t count = libusb_get_device_list(ctx, &list);
    if (count < 0) return (int)count;
    int match = 0;
    for (ssize_t i = 0; i < count; ++i) {
        struct libusb_device_descriptor desc;
        if (current && list[i] != current) continue;
        if (libusb_get_device_descriptor(list[i], &desc) != 0) continue;
        if (desc.idVendor == PONGO_USB_VENDOR && desc.idProduct == PONGO_USB_PRODUCT) {
            if (found) *found = libusb_ref_device(list[i]);
            match = 1;
            break;
        }
    }
    libusb_free_device_list(list, 1);
    return match;
}

static int USBControlTransfer(libusb_device_handle *handle, uint8_t type,
    uint8_t request, uint16_t value, uint16_t index, uint16_t length,
    void *data, uint32_t *done)
{
    int r = libusb_control_transfer(handle, type, request, value, index,
                                    data, length, 5000);
    if (r < 0) return r;
    if (done) *done = (uint32_t)r;
    else if (r != length) return LIBUSB_ERROR_IO;
    return USB_RET_SUCCESS;
}

static int USBBulkUpload(libusb_device_handle *handle, unsigned char *data, uint32_t len)
{
    // Intermediate transfers must end on a packet boundary.
    const uint32_t limit = 1024 * 1024;
    for (uint32_t done = 0; done < len; ) {
        if (stopping) return LIBUSB_ERROR_INTERRUPTED;
        int n = (int)((len - done > limit) ? limit : len - done);
        int transferred = 0;
        int r = libusb_bulk_transfer(handle, 2, data + done, n, &transferred, 15000);
        if (r != LIBUSB_SUCCESS) return r;
        if (transferred != n) return LIBUSB_ERROR_IO;
        done += (uint32_t)n;
    }
    return LIBUSB_SUCCESS;
}

// Read a complete file before notifying the device of the upload size.
static int upload(libusb_device_handle *handle, char *path)
{
    size_t len = strlen(path);
    while (len && (path[len-1] == ' ' || path[len-1] == '\t')) path[--len] = 0;
    if (len >= 2 && (*path == '"' || *path == '\'') && path[len-1] == *path) {
        path[len-1] = 0;
        ++path;
    }
    wchar_t wide[INPUT_MAX+1];
    if (!*path || !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1,
                                       wide, INPUT_MAX+1)) {
        ERR("Usage: /send \"C:\\path to\\file.bin\" (UTF-8)");
        return 0;
    }
    HANDLE file = CreateFileW(wide, GENERIC_READ, FILE_SHARE_READ, NULL,
                              OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        ERR("Cannot open file (Windows error %lu)", GetLastError());
        return 0;
    }
    LARGE_INTEGER size;
    int ret = 0;
    if (GetFileType(file) != FILE_TYPE_DISK || !GetFileSizeEx(file, &size) ||
        size.QuadPart <= 0 || size.QuadPart > UPLOADSZ_MAX) {
        ERR("Expected a regular file, 1 byte to 128 MiB.");
    } else {
        uint32_t newsz = (uint32_t)size.QuadPart;
        unsigned char *data = malloc(newsz);
        DWORD got = 0;
        if (!data || !ReadFile(file, data, newsz, &got, NULL) || got != newsz) {
            ERR("Could not read the entire file.");
        } else if (!stopping) {
            ret = USBControlTransfer(handle, 0x21, 1, 0, 0, 4, &newsz, NULL);
            if (ret == USB_RET_SUCCESS) ret = USBBulkUpload(handle, data, newsz);
            if (ret == USB_RET_SUCCESS) LOG("Uploaded %u bytes", newsz);
        }
        free(data);
    }
    CloseHandle(file);
    return ret;
}

typedef struct {
    char text[INPUT_MAX+2];
    size_t length;
    volatile LONG cancel;
    int status;
} input_t;

// ReadConsoleW preserves Unicode paths, and ReadFile handles redirected UTF-8.
static unsigned __stdcall read_line(void *arg)
{
    input_t *line = arg;
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode, n;
    size_t used = 0;
    if (GetConsoleMode(h, &mode)) {
        wchar_t buf[INPUT_MAX+2];
        bool extra = false;
        while (!line->cancel && !stopping) {
            if (!ReadConsoleW(h, buf, INPUT_MAX+1, &n, NULL)) {
                line->status = IO_ERROR;
                return 0;
            }
            if (!n || buf[0] == 26) { line->status = END_SESSION; return 0; }
            if (buf[n-1] != '\n') { extra = true; continue; }
            if (extra) { used = INPUT_MAX+1; break; }
            --n;
            if (n && buf[n-1] == '\r') --n;
            if (n) {
                int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, buf,
                             (int)n, line->text, INPUT_MAX, NULL, NULL);
                used = bytes ? (size_t)bytes : INPUT_MAX+1;
            }
            break;
        }
    } else {
        while (!line->cancel && !stopping) {
            char ch;
            if (!ReadFile(h, &ch, 1, &n, NULL)) {
                if (GetLastError() != ERROR_BROKEN_PIPE) { line->status = IO_ERROR; return 0; }
                n = 0;
            }
            if (!n) {
                if (!used) { line->status = END_SESSION; return 0; }
                break;
            }
            if (ch == '\n') break;
            if (used <= INPUT_MAX) line->text[used++] = ch;
        }
        if (used && line->text[used-1] == '\r') --used;
    }
    if (used > INPUT_MAX || memchr(line->text, 0, used)) {
        line->status = 2;  // discard line
    } else {
        line->length = used;
        line->text[used] = 0;
    }
    return 0;
}

static int input_line(libusb_device_handle *handle, input_t *line)
{
    HANDLE reader = (HANDLE)_beginthreadex(NULL, 0, read_line, line, 0, NULL);
    if (!reader) return IO_ERROR;
    int ret = 0;
    while (WaitForSingleObject(reader, 450) == WAIT_TIMEOUT) {
        if (stopping) { ret = END_SESSION; break; }
        int seen = find_device(libusb_get_device(handle), NULL);
        if (seen <= 0) { ret = seen < 0 ? seen : LIBUSB_ERROR_NO_DEVICE; break; }
    }
    if (ret) {
        InterlockedExchange(&line->cancel, 1);
        do { CancelSynchronousIo(reader); }
        while (WaitForSingleObject(reader, 40) == WAIT_TIMEOUT);
    }
    CloseHandle(reader);
    return ret ? ret : line->status;
}

static bool write_stdout(const char *buf, uint32_t len)
{
    while (len) {
        DWORD n;
        if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), buf, len, &n, NULL) || !n)
            return false;
        buf += n;
        len -= n;
    }
    return true;
}

static void local_help(void)
{
    LOG("/send <file>   Upload a file to PongoOS (up to 128 MiB)");
    LOG("/help or /     Show local commands");
    LOG("/quit          Close PongoTerm");
}

static int io_main(libusb_device_handle *handle)
{
    int ret = USB_RET_SUCCESS;
    char prompt[64] = "> ";
    uint32_t plen = 2;
    while(!stopping)
    {
        char buf[0x2000] = {0};
        uint32_t outpos = 0;
        uint32_t outlen = 0;
        uint8_t in_progress = 1;
        while(in_progress && !stopping)
        {
            ret = USBControlTransfer(handle, 0xa1, 2, 0, 0, (uint16_t)sizeof(in_progress), &in_progress, NULL);
            if(ret == USB_RET_SUCCESS)
            {
                ret = USBControlTransfer(handle, 0xa1, 1, 0, 0, 0x1000, buf + outpos, &outlen);
                if(ret == USB_RET_SUCCESS)
                {
                    if (!write_stdout(buf + outpos, outlen)) return IO_ERROR;
                    outpos += outlen;
                    if(outpos > 0x1000)
                    {
                        memmove(buf, buf + outpos - 0x1000, 0x1000);
                        outpos = 0x1000;
                    }
                }
            }
            if(ret != USB_RET_SUCCESS)
            {
                return ret;
            }
        }
        if(outpos > 0)
        {
            // Record prompt
            uint32_t start = outpos;
            for(uint32_t end = outpos > 64 ? outpos - 64 : 0; start > end; --start)
            {
                if(buf[start-1] == '\n')
                {
                    break;
                }
            }
            plen = outpos - start;
            memcpy(prompt, buf + start, plen);
        }
        else
        {
            // Re-emit prompt
            if (!write_stdout(prompt, plen)) return IO_ERROR;
        }
        ret = USBControlTransfer(handle, 0x21, 4, 0xffff, 0, 0, NULL, NULL);
        if(ret != USB_RET_SUCCESS)
        {
            return ret;
        }
        if (stopping) break;
        input_t line = {0};
        ret = input_line(handle, &line);
        if (stopping) break;
        if (ret == 2) { ERR("Invalid or oversized input discarded."); continue; }
        if (ret) return ret;
        char *cmd = line.text;
        if (cmd[0] == '/') {
            char *arg = cmd + 1;
            arg += strcspn(arg, " \t");
            if (*arg) { *arg++ = 0; arg += strspn(arg, " \t"); }
            if (!strcmp(cmd, "/quit") || !strcmp(cmd, "/exit")) return END_SESSION;
            if (!strcmp(cmd, "/send")) ret = upload(handle, arg);
            else {
                if (strcmp(cmd, "/") && strcmp(cmd, "/help")) ERR("Unknown local command.");
                local_help();
            }
        } else {
            if (line.length >= CMD_LEN_MAX) {
                ERR("Limit: 512 bytes including the final newline.");
                continue;
            }
            cmd[line.length++] = '\n';
            if (gBlockIO) ret = USBControlTransfer(handle, 0x21, 4, 1, 0, 0, NULL, NULL);
            if (ret == USB_RET_SUCCESS)
                ret = USBControlTransfer(handle, 0x21, 3, 0, 0, (uint16_t)line.length, cmd, NULL);
        }
        if (ret != USB_RET_SUCCESS) return ret;
    }
    return END_SESSION;
}

static int session(libusb_device *dev)
{
    libusb_device_handle *handle = NULL;
    int r = libusb_open(dev, &handle);
    if (r != 0) { ERR("libusb_open failed. Check the driver for 05AC:4141."); return r; }
    // WinUSB uses the first configuration. Never detach or replace a driver.
    int config = 0;
    r = libusb_get_configuration(handle, &config);
    if (!r && config != 1) r = libusb_set_configuration(handle, 1);
    if (!r) r = libusb_claim_interface(handle, 0);
    if (!r) {
        LOG("[Connected] Type /help for local commands, /quit to exit.");
        r = io_main(handle);
        libusb_release_interface(handle, 0);
    } else {
        ERR("Cannot use interface 0. Check the driver and close other USB clients.");
    }
    libusb_close(handle);
    return r;
}

static int pongoterm_main(bool check)
{
    if (!check) LOG("Waiting for PongoOS USB 05AC:4141 (Ctrl+C to exit)...");
    while (!stopping) {
        libusb_device *dev = NULL;
        int r = find_device(NULL, &dev);
        if (r < 0) {
            ERR("libusb_get_device_list: %s", libusb_error_name(r));
            return 1;
        }
        if (check) {
            if (dev) libusb_unref_device(dev);
            LOG("USB enumeration OK. PongoOS 05AC:4141 %s.", r ? "found" : "not found");
            return r ? 0 : 2;
        }
        if (!dev) { Sleep(500); continue; }
        r = session(dev);
        libusb_unref_device(dev);
        if (stopping || r == END_SESSION) break;
        if (r == LIBUSB_ERROR_NO_DEVICE) {
            LOG("[Disconnected] Waiting for PongoOS...");
            Sleep(500);
            continue;
        }
        if (r == IO_ERROR) ERR("Console input/output error.");
        else ERR("USB error: %s", libusb_error_name(r));
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    bool check = false;
    if (argc == 2 && !strcmp(argv[1], "-n")) gBlockIO = false;
    else if (argc == 2 && !strcmp(argv[1], "--check")) check = true;
    else if (argc != 1) {
        bool help = argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"));
        LOG("Usage: pongoterm.exe [-n | --check | --help]");
        LOG("  Default: wait for a device already running PongoOS (USB 05AC:4141).");
        LOG("  -n       Do not request blocking output from PongoOS.");
        LOG("  --check  Enumerate USB only. Exit 0: present, 2: absent, 1: error.");
        if (help) local_help();
        return help ? 0 : 1;
    }
    const struct libusb_version *v = libusb_get_version();
    LOG("PongoTerm | Windows x64 | libusb %u.%u.%u", v->major, v->minor, v->micro);
    int r = libusb_init_context(&ctx, NULL, 0);
    if (r) { ERR("libusb_init_context: %s", libusb_error_name(r)); return 1; }
    SetConsoleCtrlHandler(on_break, TRUE);
    r = pongoterm_main(check);
    libusb_exit(ctx);
    SetConsoleCtrlHandler(on_break, FALSE);
    return r;
}
