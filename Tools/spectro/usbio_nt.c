
/* General USB I/O support, MSWin native libusb0.sys + WinUSB implementation. */
/* This file is conditionally #included into usbio.c */
 
/* 
 * Argyll Color Management System
 *
 * Author: Graeme W. Gill
 * Date:   2006/22/4
 *
 * Copyright 2006 - 2013 Graeme W. Gill
 * All rights reserved.
 *
 * WinUSB (winusb.dll + SetupAPI) native backend added for Windows 10/11 inbox WinUSB devices
 * (such as Datacolor Spyder / SpyderPro 085C:0A0B).
 *
 * This material is licenced under the GNU GENERAL PUBLIC LICENSE Version 2 or later :-
 * see the License2.txt file for licencing details.
 */

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <ctype.h>
#include <windows.h>
#include <winioctl.h>
#include <setupapi.h>
#ifdef interface
# undef interface
#endif
#include <driver_api.h>

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "advapi32.lib")

#undef DEBUG		/* Turn on debug messages */

#define LIBUSBW1_MAX_DEVICES 255
#define LIBUSBW1_PATH_MAX 512
#define LIBUSBW1_DEFAULT_TIMEOUT 5000

/* -------------------------------------------------------------------------- */
/* Dynamic WinUSB (winusb.dll) & CancelIoEx definitions                       */
/* -------------------------------------------------------------------------- */

#define WINUSB_AUTO_CLEAR_STALL        0x02
#define WINUSB_PIPE_TRANSFER_TIMEOUT   0x03
#define WINUSB_ALLOW_PARTIAL_READS     0x05

#pragma pack(push, 1)
typedef struct _AGY_WINUSB_SETUP_PACKET {
	UCHAR   RequestType;
	UCHAR   Request;
	USHORT  Value;
	USHORT  Index;
	USHORT  Length;
} AGY_WINUSB_SETUP_PACKET;
#pragma pack(pop)

typedef BOOL (__stdcall *pfn_WinUsb_Initialize_t)(HANDLE DeviceHandle, PVOID *InterfaceHandle);
typedef BOOL (__stdcall *pfn_WinUsb_Free_t)(PVOID InterfaceHandle);
typedef BOOL (__stdcall *pfn_WinUsb_GetAssociatedInterface_t)(PVOID InterfaceHandle, UCHAR AssociatedInterfaceIndex, PVOID *AssociatedInterfaceHandle);
typedef BOOL (__stdcall *pfn_WinUsb_GetDescriptor_t)(PVOID InterfaceHandle, UCHAR DescriptorType, UCHAR Index, USHORT LanguageID, PUCHAR Buffer, ULONG BufferLength, PULONG LengthTransferred);
typedef BOOL (__stdcall *pfn_WinUsb_SetCurrentAlternateSetting_t)(PVOID InterfaceHandle, UCHAR SettingNumber);
typedef BOOL (__stdcall *pfn_WinUsb_GetCurrentAlternateSetting_t)(PVOID InterfaceHandle, PUCHAR SettingNumber);
typedef BOOL (__stdcall *pfn_WinUsb_SetPipePolicy_t)(PVOID InterfaceHandle, UCHAR PipeID, ULONG PolicyType, ULONG ValueLength, PVOID Value);
typedef BOOL (__stdcall *pfn_WinUsb_ReadPipe_t)(PVOID InterfaceHandle, UCHAR PipeID, PUCHAR Buffer, ULONG BufferLength, PULONG LengthTransferred, LPOVERLAPPED Overlapped);
typedef BOOL (__stdcall *pfn_WinUsb_WritePipe_t)(PVOID InterfaceHandle, UCHAR PipeID, PUCHAR Buffer, ULONG BufferLength, PULONG LengthTransferred, LPOVERLAPPED Overlapped);
typedef BOOL (__stdcall *pfn_WinUsb_ControlTransfer_t)(PVOID InterfaceHandle, AGY_WINUSB_SETUP_PACKET SetupPacket, PUCHAR Buffer, ULONG BufferLength, PULONG LengthTransferred, LPOVERLAPPED Overlapped);
typedef BOOL (__stdcall *pfn_WinUsb_ResetPipe_t)(PVOID InterfaceHandle, UCHAR PipeID);
typedef BOOL (__stdcall *pfn_WinUsb_AbortPipe_t)(PVOID InterfaceHandle, UCHAR PipeID);
typedef BOOL (__stdcall *pfn_WinUsb_FlushPipe_t)(PVOID InterfaceHandle, UCHAR PipeID);
typedef BOOL (__stdcall *pfn_WinUsb_GetOverlappedResult_t)(PVOID InterfaceHandle, LPOVERLAPPED lpOverlapped, LPDWORD lpNumberOfBytesTransferred, BOOL bWait);
typedef BOOL (__stdcall *pfn_CancelIoEx_t)(HANDLE hFile, LPOVERLAPPED lpOverlapped);

static volatile LONG g_winusb_state = 0; /* 0 = uninit, 1 = initing, 2 = ready, -1 = unavailable */
static pfn_WinUsb_Initialize_t                 pWinUsb_Initialize = NULL;
static pfn_WinUsb_Free_t                       pWinUsb_Free = NULL;
static pfn_WinUsb_GetAssociatedInterface_t     pWinUsb_GetAssociatedInterface = NULL;
static pfn_WinUsb_GetDescriptor_t              pWinUsb_GetDescriptor = NULL;
static pfn_WinUsb_SetCurrentAlternateSetting_t pWinUsb_SetCurrentAlternateSetting = NULL;
static pfn_WinUsb_GetCurrentAlternateSetting_t pWinUsb_GetCurrentAlternateSetting = NULL;
static pfn_WinUsb_SetPipePolicy_t              pWinUsb_SetPipePolicy = NULL;
static pfn_WinUsb_ReadPipe_t                   pWinUsb_ReadPipe = NULL;
static pfn_WinUsb_WritePipe_t                  pWinUsb_WritePipe = NULL;
static pfn_WinUsb_ControlTransfer_t            pWinUsb_ControlTransfer = NULL;
static pfn_WinUsb_ResetPipe_t                  pWinUsb_ResetPipe = NULL;
static pfn_WinUsb_AbortPipe_t                  pWinUsb_AbortPipe = NULL;
static pfn_WinUsb_FlushPipe_t                  pWinUsb_FlushPipe = NULL;
static pfn_WinUsb_GetOverlappedResult_t        pWinUsb_GetOverlappedResult = NULL;
static pfn_CancelIoEx_t                        pCancelIoEx = NULL;

typedef struct {
	PVOID iface_handle;
	HANDLE dev_handle;
	LPOVERLAPPED olap;
	unsigned char endpoint;
} winusb_cancel_ctx;

static int init_winusb(void) {
	LONG st = InterlockedCompareExchange(&g_winusb_state, 1, 0);
	if (st == 2)
		return 1;
	if (st == -1)
		return 0;
	if (st == 1) {
		while (g_winusb_state == 1)
			Sleep(1);
		return (g_winusb_state == 2) ? 1 : 0;
	}

	{
		HMODULE hWinUsb = LoadLibraryA("winusb.dll");
		HMODULE hKernel = GetModuleHandleA("kernel32.dll");
		if (hKernel != NULL) {
			pCancelIoEx = (pfn_CancelIoEx_t)GetProcAddress(hKernel, "CancelIoEx");
		}
		if (hWinUsb == NULL) {
			InterlockedExchange(&g_winusb_state, -1);
			return 0;
		}
		pWinUsb_Initialize                 = (pfn_WinUsb_Initialize_t)GetProcAddress(hWinUsb, "WinUsb_Initialize");
		pWinUsb_Free                       = (pfn_WinUsb_Free_t)GetProcAddress(hWinUsb, "WinUsb_Free");
		pWinUsb_GetAssociatedInterface     = (pfn_WinUsb_GetAssociatedInterface_t)GetProcAddress(hWinUsb, "WinUsb_GetAssociatedInterface");
		pWinUsb_GetDescriptor              = (pfn_WinUsb_GetDescriptor_t)GetProcAddress(hWinUsb, "WinUsb_GetDescriptor");
		pWinUsb_SetCurrentAlternateSetting = (pfn_WinUsb_SetCurrentAlternateSetting_t)GetProcAddress(hWinUsb, "WinUsb_SetCurrentAlternateSetting");
		pWinUsb_GetCurrentAlternateSetting = (pfn_WinUsb_GetCurrentAlternateSetting_t)GetProcAddress(hWinUsb, "WinUsb_GetCurrentAlternateSetting");
		pWinUsb_SetPipePolicy              = (pfn_WinUsb_SetPipePolicy_t)GetProcAddress(hWinUsb, "WinUsb_SetPipePolicy");
		pWinUsb_ReadPipe                   = (pfn_WinUsb_ReadPipe_t)GetProcAddress(hWinUsb, "WinUsb_ReadPipe");
		pWinUsb_WritePipe                  = (pfn_WinUsb_WritePipe_t)GetProcAddress(hWinUsb, "WinUsb_WritePipe");
		pWinUsb_ControlTransfer            = (pfn_WinUsb_ControlTransfer_t)GetProcAddress(hWinUsb, "WinUsb_ControlTransfer");
		pWinUsb_ResetPipe                  = (pfn_WinUsb_ResetPipe_t)GetProcAddress(hWinUsb, "WinUsb_ResetPipe");
		pWinUsb_AbortPipe                  = (pfn_WinUsb_AbortPipe_t)GetProcAddress(hWinUsb, "WinUsb_AbortPipe");
		pWinUsb_FlushPipe                  = (pfn_WinUsb_FlushPipe_t)GetProcAddress(hWinUsb, "WinUsb_FlushPipe");
		pWinUsb_GetOverlappedResult        = (pfn_WinUsb_GetOverlappedResult_t)GetProcAddress(hWinUsb, "WinUsb_GetOverlappedResult");

		if (pWinUsb_Initialize == NULL
		 || pWinUsb_Free == NULL
		 || pWinUsb_GetDescriptor == NULL
		 || pWinUsb_SetPipePolicy == NULL
		 || pWinUsb_ReadPipe == NULL
		 || pWinUsb_WritePipe == NULL
		 || pWinUsb_ControlTransfer == NULL
		 || pWinUsb_ResetPipe == NULL
		 || pWinUsb_AbortPipe == NULL
		 || pWinUsb_GetOverlappedResult == NULL) {
			InterlockedExchange(&g_winusb_state, -1);
			return 0;
		}
		InterlockedExchange(&g_winusb_state, 2);
		return 1;
	}
}

/* Known DeviceInterfaceGUIDs used by colorimeters under Windows WinUSB:
 * 1) Datacolor MS OS WinUSB GUID: {3C5E1462-5695-4E18-876B-F3F3D08AAF18}
 * 2) ArgyllCMS DeviceGUID:        {247E32A0-32F9-11DF-AACC-0002A5D5C51B}
 * 3) GUID_DEVINTERFACE_USB_DEVICE:{A5DCBF10-6530-11D2-901F-00C04FB951ED}
 */
static const GUID g_known_winusb_guids[] = {
	{ 0x3c5e1462, 0x5695, 0x4e18, { 0x87, 0x6b, 0xf3, 0xf3, 0xd0, 0x8a, 0xaf, 0x18 } },
	{ 0x247e32a0, 0x32f9, 0x11df, { 0xaa, 0xcc, 0x00, 0x02, 0xa5, 0xd5, 0xc5, 0x1b } },
	{ 0xa5dcbf10, 0x6530, 0x11d2, { 0x90, 0x1f, 0x00, 0xc0, 0x4f, 0xb9, 0x51, 0xed } }
};

/* USB descriptors are little endian */

/* Take a word sized return buffer, and convert it to an unsigned int */
static unsigned int buf2uint(unsigned char *buf) {
	unsigned int val;
	val = buf[3];
	val = ((val << 8) + (0xff & buf[2]));
	val = ((val << 8) + (0xff & buf[1]));
	val = ((val << 8) + (0xff & buf[0]));
	return val;
}

/* Take a short sized return buffer, and convert it to an int */
static unsigned int buf2ushort(unsigned char *buf) {
	unsigned int val;
	val = buf[1];
	val = ((val << 8) + (0xff & buf[0]));
	return val;
}

/* Take an int, and convert it into a byte buffer */
static void int2buf(unsigned char *buf, int inv) {
	buf[0] = (inv >> 0) & 0xff;
	buf[1] = (inv >> 8) & 0xff;
	buf[2] = (inv >> 16) & 0xff;
	buf[3] = (inv >> 24) & 0xff;
}

/* Take a short, and convert it into a byte buffer */
static void short2buf(unsigned char *buf, int inv) {
	buf[0] = (inv >> 0) & 0xff;
	buf[1] = (inv >> 8) & 0xff;
}

/* Parse hex VID_xxxx and PID_yyyy case-insensitively from a DevicePath or HardwareID */
static int parse_vid_pid_str(const char *s, unsigned int *pvid, unsigned int *ppid) {
	int got_vid = 0, got_pid = 0;
	const char *p;
	if (s == NULL)
		return 0;
	for (p = s; *p != '\0'; p++) {
		if (!got_vid
		 && (p[0] == 'v' || p[0] == 'V')
		 && (p[1] == 'i' || p[1] == 'I')
		 && (p[2] == 'd' || p[2] == 'D')
		 && p[3] == '_'
		 && isxdigit((unsigned char)p[4])
		 && isxdigit((unsigned char)p[5])
		 && isxdigit((unsigned char)p[6])
		 && isxdigit((unsigned char)p[7])) {
			char hex[5];
			memcpy(hex, p + 4, 4);
			hex[4] = '\0';
			*pvid = (unsigned int)strtoul(hex, NULL, 16);
			got_vid = 1;
		} else if (!got_pid
		 && (p[0] == 'p' || p[0] == 'P')
		 && (p[1] == 'i' || p[1] == 'I')
		 && (p[2] == 'd' || p[2] == 'D')
		 && p[3] == '_'
		 && isxdigit((unsigned char)p[4])
		 && isxdigit((unsigned char)p[5])
		 && isxdigit((unsigned char)p[6])
		 && isxdigit((unsigned char)p[7])) {
			char hex[5];
			memcpy(hex, p + 4, 4);
			hex[4] = '\0';
			*ppid = (unsigned int)strtoul(hex, NULL, 16);
			got_pid = 1;
		}
		if (got_vid && got_pid)
			return 1;
	}
	return 0;
}

/* Parse "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}" into a GUID */
static int parse_guid_string(const char *s, GUID *out_guid) {
	unsigned long d1;
	unsigned int d2, d3, b[8];
	int n;
	if (s == NULL || out_guid == NULL)
		return 0;
	while (*s != '\0' && *s != '{')
		s++;
	if (*s != '{')
		return 0;
	n = sscanf(s, "{%8lx-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x}",
	           &d1, &d2, &d3, &b[0], &b[1], &b[2], &b[3], &b[4], &b[5], &b[6], &b[7]);
	if (n != 11)
		return 0;
	out_guid->Data1 = d1;
	out_guid->Data2 = (USHORT)d2;
	out_guid->Data3 = (USHORT)d3;
	for (n = 0; n < 8; n++)
		out_guid->Data4[n] = (BYTE)b[n];
	return 1;
}

typedef struct {
	DWORD devinsts[256];
	int n_devinsts;
	unsigned int libusb_vids[64];
	unsigned int libusb_pids[64];
	int n_libusb;
} usb_enum_dedup;

static int is_devinst_seen(const usb_enum_dedup *dd, DWORD devinst) {
	int i;
	for (i = 0; i < dd->n_devinsts; i++) {
		if (dd->devinsts[i] == devinst)
			return 1;
	}
	return 0;
}

static void mark_devinst_seen(usb_enum_dedup *dd, DWORD devinst) {
	if (dd->n_devinsts < 256 && !is_devinst_seen(dd, devinst))
		dd->devinsts[dd->n_devinsts++] = devinst;
}

static int is_vidpid_in_libusb(const usb_enum_dedup *dd, unsigned int vid, unsigned int pid) {
	int i;
	for (i = 0; i < dd->n_libusb; i++) {
		if (dd->libusb_vids[i] == vid && dd->libusb_pids[i] == pid)
			return 1;
	}
	return 0;
}

/* Enumerate all present WinUSB device interfaces matching a specific GUID */
static int enum_winusb_for_guid(icompaths *p, const GUID *guid, usb_enum_dedup *dd) {
	HDEVINFO hDevInfo;
	DWORD idx;

	hDevInfo = SetupDiGetClassDevsA(guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
	if (hDevInfo == INVALID_HANDLE_VALUE)
		return ICOM_OK;

	for (idx = 0; ; idx++) {
		SP_DEVICE_INTERFACE_DATA ifData;
		SP_DEVINFO_DATA devInfo;
		DWORD reqSize = 0;
		PSP_DEVICE_INTERFACE_DETAIL_DATA_A detail = NULL;
		unsigned int vid = 0, pid = 0, nep10 = 0xffff;
		unsigned int configix, nconfig;
		devType itype;
		HANDLE hDev = INVALID_HANDLE_VALUE;
		PVOID hWinUsb = NULL;
		unsigned char buf[IUSB_DESC_TYPE_DEVICE_SIZE];
		ULONG xferred = 0;
		struct usb_idevice *usbd = NULL;
		int rv;

		memset(&ifData, 0, sizeof(ifData));
		ifData.cbSize = sizeof(SP_DEVICE_INTERFACE_DATA);
		if (!SetupDiEnumDeviceInterfaces(hDevInfo, NULL, guid, idx, &ifData))
			break;

		SetupDiGetDeviceInterfaceDetailA(hDevInfo, &ifData, NULL, 0, &reqSize, NULL);
		if (reqSize == 0 || reqSize > 4096)
			continue;

		detail = (PSP_DEVICE_INTERFACE_DETAIL_DATA_A)calloc(1, reqSize);
		if (detail == NULL)
			continue;
		detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);

		memset(&devInfo, 0, sizeof(devInfo));
		devInfo.cbSize = sizeof(SP_DEVINFO_DATA);

		if (!SetupDiGetDeviceInterfaceDetailA(hDevInfo, &ifData, detail, reqSize, NULL, &devInfo)) {
			free(detail);
			continue;
		}

		/* Deduplicate by DevInst if already added on an earlier GUID pass */
		if (is_devinst_seen(dd, devInfo.DevInst)) {
			free(detail);
			continue;
		}

		/* Safety filter: check VID/PID BEFORE opening any Win32 handle! */
		if (!parse_vid_pid_str(detail->DevicePath, &vid, &pid)) {
			char hwid[1024];
			memset(hwid, 0, sizeof(hwid));
			if (SetupDiGetDeviceRegistryPropertyA(hDevInfo, &devInfo, SPDRP_HARDWAREID,
			                                      NULL, (PBYTE)hwid, sizeof(hwid) - 2, NULL)) {
				const char *hp = hwid;
				while (*hp != '\0') {
					if (parse_vid_pid_str(hp, &vid, &pid))
						break;
					hp += strlen(hp) + 1;
				}
			}
		}

		if ((vid == 0 && pid == 0) || inst_usb_match(vid, pid, 0) == instUnknown) {
			free(detail);
			continue;
		}

		if (is_vidpid_in_libusb(dd, vid, pid)) {
			a1logd(p->log, 6, "usb_get_paths(WinUSB): skipping vid 0x%04x pid 0x%04x (already via libusb0)\n", vid, pid);
			free(detail);
			continue;
		}

		a1logd(p->log, 6, "usb_get_paths(WinUSB): probing recognized instrument vid 0x%04x pid 0x%04x path '%s'\n",
		       vid, pid, detail->DevicePath);

		hDev = CreateFileA(detail->DevicePath,
		                   GENERIC_READ | GENERIC_WRITE,
		                   FILE_SHARE_READ | FILE_SHARE_WRITE,
		                   NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
		if (hDev == INVALID_HANDLE_VALUE) {
			a1logd(p->log, 6, "usb_get_paths(WinUSB): CreateFile failed (%lu) on '%s'\n",
			       GetLastError(), detail->DevicePath);
			free(detail);
			continue;
		}

		if (!pWinUsb_Initialize(hDev, &hWinUsb)) {
			a1logd(p->log, 6, "usb_get_paths(WinUSB): WinUsb_Initialize failed (%lu) on '%s'\n",
			       GetLastError(), detail->DevicePath);
			CloseHandle(hDev);
			free(detail);
			continue;
		}

		/* Query USB_DEVICE_DESCRIPTOR (0x01) */
		xferred = 0;
		if (!pWinUsb_GetDescriptor(hWinUsb, IUSB_DESC_TYPE_DEVICE, 0, 0,
		                           buf, IUSB_DESC_TYPE_DEVICE_SIZE, &xferred)
		 || xferred < IUSB_DESC_TYPE_DEVICE_SIZE) {
			a1logd(p->log, 1, "usb_get_paths(WinUSB): failed to read device descriptor '%s'\n", detail->DevicePath);
			pWinUsb_Free(hWinUsb);
			CloseHandle(hDev);
			free(detail);
			continue;
		}

		vid = buf2ushort(buf + 8);
		pid = buf2ushort(buf + 10);
		nconfig = buf[17];

		if ((itype = inst_usb_match(vid, pid, 0)) == instUnknown) {
			pWinUsb_Free(hWinUsb);
			CloseHandle(hDev);
			free(detail);
			continue;
		}

		usbd = (struct usb_idevice *)calloc(sizeof(struct usb_idevice), 1);
		if (usbd == NULL) {
			a1loge(p->log, ICOM_SYS, "usb_get_paths(WinUSB): calloc failed!\n");
			pWinUsb_Free(hWinUsb);
			CloseHandle(hDev);
			free(detail);
			SetupDiDestroyDeviceInfoList(hDevInfo);
			return ICOM_SYS;
		}

		usbd->is_winusb = 1;
		usbd->nconfig = nconfig;
		usbd->handle = INVALID_HANDLE_VALUE;

		for (configix = 0; configix < nconfig; configix++) {
			unsigned char hdr[IUSB_DESC_TYPE_CONFIG_SIZE];
			unsigned char *buf2 = NULL, *bp, *zp;
			int configno, totlen;
			unsigned int ninfaces, nep;
			int ifaceno = 0;

			xferred = 0;
			if (!pWinUsb_GetDescriptor(hWinUsb, IUSB_DESC_TYPE_CONFIG, (UCHAR)configix, 0,
			                           hdr, IUSB_DESC_TYPE_CONFIG_SIZE, &xferred)
			 || xferred < IUSB_DESC_TYPE_CONFIG_SIZE) {
				a1logd(p->log, 1, "usb_get_paths(WinUSB): failed to read configix %u header\n", configix);
				break;
			}

			configno = hdr[5];
			if (configno != 1)
				continue;

			totlen = buf2ushort(hdr + 2);
			if (totlen < IUSB_DESC_TYPE_CONFIG_SIZE) {
				a1logd(p->log, 1, "usb_get_paths(WinUSB): strange config totlen %d\n", totlen);
				break;
			}

			buf2 = (unsigned char *)calloc(1, totlen);
			if (buf2 == NULL) {
				free(usbd);
				pWinUsb_Free(hWinUsb);
				CloseHandle(hDev);
				free(detail);
				SetupDiDestroyDeviceInfoList(hDevInfo);
				return ICOM_SYS;
			}

			xferred = 0;
			if (!pWinUsb_GetDescriptor(hWinUsb, IUSB_DESC_TYPE_CONFIG, (UCHAR)configix, 0,
			                           buf2, (ULONG)totlen, &xferred)
			 || (int)xferred < totlen) {
				a1logd(p->log, 1, "usb_get_paths(WinUSB): failed to read full config descriptor (%lu/%d)\n",
				       xferred, totlen);
				free(buf2);
				break;
			}

			bp = buf2 + buf2[0];
			zp = buf2 + totlen;
			ninfaces = 0;
			nep = 0;
			usbd->nifce = buf2[4];
			usbd->config = configno = buf2[5];

			for (; bp < zp && bp[0] > 0; bp += bp[0]) {
				if ((bp + 1) >= zp)
					break;
				if (bp[1] == IUSB_DESC_TYPE_INTERFACE) {
					ninfaces++;
					if ((bp + 2) >= zp)
						break;
					ifaceno = bp[2];
				} else if (bp[1] == IUSB_DESC_TYPE_ENDPOINT) {
					nep++;
					if ((bp + 5) >= zp)
						break;
					if (configno == 1) {
						int ad = bp[2];
						nep10 = nep;
						usbd->EPINFO(ad).valid = 1;
						usbd->EPINFO(ad).addr = ad;
						usbd->EPINFO(ad).packetsize = buf2ushort(bp + 4);
						usbd->EPINFO(ad).type = bp[3] & IUSB_ENDPOINT_TYPE_MASK;
						usbd->EPINFO(ad).interface = ifaceno;
						a1logd(p->log, 6, "WinUSB set ep ad 0x%x packetsize %d type %d iface %d\n",
						       ad, usbd->EPINFO(ad).packetsize, usbd->EPINFO(ad).type, ifaceno);
					}
				}
			}
			free(buf2);
			break;
		}

		pWinUsb_Free(hWinUsb);
		CloseHandle(hDev);

		if (nep10 == 0xffff) {
			a1logd(p->log, 1, "usb_get_paths(WinUSB): failed to find endpoints for '%s'\n", detail->DevicePath);
			free(usbd);
			free(detail);
			continue;
		}

		if ((itype = inst_usb_match(vid, pid, nep10)) != instUnknown) {
			char pname[400];
			a1logd(p->log, 1, "usb_get_paths(WinUSB): found instrument vid 0x%04x, pid 0x%04x (%s)\n",
			       vid, pid, inst_name(itype));

			_snprintf(pname, sizeof(pname) - 1, "winusb:%04x:%04x (%s)", vid, pid, inst_name(itype));
			pname[sizeof(pname) - 1] = '\0';

			if ((usbd->dpath = _strdup(detail->DevicePath)) == NULL) {
				free(usbd);
				free(detail);
				SetupDiDestroyDeviceInfoList(hDevInfo);
				return ICOM_SYS;
			}

			mark_devinst_seen(dd, devInfo.DevInst);
			free(detail);

			if ((rv = p->add_usb(p, pname, vid, pid, nep10, usbd, itype)) != ICOM_OK) {
				SetupDiDestroyDeviceInfoList(hDevInfo);
				return rv;
			}
		} else {
			free(usbd);
			free(detail);
		}
	}

	SetupDiDestroyDeviceInfoList(hDevInfo);
	return ICOM_OK;
}

/* Fallback scan for any colorimeter bound to WinUSB under a custom/Zadig DeviceInterfaceGUID */
static int enum_winusb_custom_guids(icompaths *p, usb_enum_dedup *dd) {
	HDEVINFO hDevs;
	DWORD devIdx;

	hDevs = SetupDiGetClassDevsA(NULL, "USB", NULL, DIGCF_PRESENT | DIGCF_ALLCLASSES);
	if (hDevs == INVALID_HANDLE_VALUE)
		return ICOM_OK;

	for (devIdx = 0; ; devIdx++) {
		SP_DEVINFO_DATA devInfo;
		char hwid[1024];
		unsigned int vid = 0, pid = 0;
		HKEY hKey;

		memset(&devInfo, 0, sizeof(devInfo));
		devInfo.cbSize = sizeof(SP_DEVINFO_DATA);
		if (!SetupDiEnumDeviceInfo(hDevs, devIdx, &devInfo))
			break;

		if (is_devinst_seen(dd, devInfo.DevInst))
			continue;

		memset(hwid, 0, sizeof(hwid));
		if (!SetupDiGetDeviceRegistryPropertyA(hDevs, &devInfo, SPDRP_HARDWAREID,
		                                       NULL, (PBYTE)hwid, sizeof(hwid) - 2, NULL))
			continue;

		{
			const char *hp = hwid;
			while (*hp != '\0') {
				if (parse_vid_pid_str(hp, &vid, &pid))
					break;
				hp += strlen(hp) + 1;
			}
		}

		if ((vid == 0 && pid == 0)
		 || inst_usb_match(vid, pid, 0) == instUnknown
		 || is_vidpid_in_libusb(dd, vid, pid))
			continue;

		hKey = SetupDiOpenDevRegKey(hDevs, &devInfo, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
		if (hKey != INVALID_HANDLE_VALUE) {
			char gbuf[512];
			DWORD gtype = 0, gsize = sizeof(gbuf) - 2;
			memset(gbuf, 0, sizeof(gbuf));
			if (RegQueryValueExA(hKey, "DeviceInterfaceGUIDs", NULL, &gtype, (LPBYTE)gbuf, &gsize) == ERROR_SUCCESS
			 || RegQueryValueExA(hKey, "DeviceInterfaceGUID", NULL, &gtype, (LPBYTE)gbuf, &gsize) == ERROR_SUCCESS) {
				const char *gp = gbuf;
				while (*gp != '\0') {
					GUID customGuid;
					if (parse_guid_string(gp, &customGuid)) {
						int rv = enum_winusb_for_guid(p, &customGuid, dd);
						if (rv != ICOM_OK) {
							RegCloseKey(hKey);
							SetupDiDestroyDeviceInfoList(hDevs);
							return rv;
						}
					}
					if (gtype != REG_MULTI_SZ)
						break;
					gp += strlen(gp) + 1;
				}
			}
			RegCloseKey(hKey);
		}
	}

	SetupDiDestroyDeviceInfoList(hDevs);
	return ICOM_OK;
}

/* Do a synchronous request. Return an ICOM error */
static int do_sync_io(
HANDLE handle,
unsigned int ioctl,
void *out, int outsz,
void *in, int insz,
int *retsz) {
	OVERLAPPED olaps;
	DWORD xlength;

	memset(&olaps, 0, sizeof(OVERLAPPED));	
	if (retsz != NULL)
		*retsz = 0;

	if ((olaps.hEvent = CreateEvent(NULL, TRUE, FALSE, NULL)) == NULL)
		return ICOM_SYS;
	
	if (!DeviceIoControl(handle, ioctl, out, outsz, in, insz, &xlength, &olaps)) {
		if (GetLastError() != ERROR_IO_PENDING) {
			CloseHandle(olaps.hEvent);
			return ICOM_USBW;
		}
		if (!GetOverlappedResult(handle, &olaps, &xlength, TRUE)) {
			CloseHandle(olaps.hEvent);
			return ICOM_USBR;
		}
	}
	CloseHandle(olaps.hEvent);
	if (retsz != NULL)
		*retsz = (int)xlength;

	return ICOM_OK;
}

/* Add paths to USB connected device (legacy libusb0.sys + native WinUSB) */
/* Return an icom error */
int usb_get_paths(
icompaths *p 
) {
	unsigned int vid, pid;
	unsigned int configix, nconfig, nifce;
	devType itype;
	struct usb_idevice *usbd = NULL;
	int rv, retsz, i;
	usb_enum_dedup dedup;

	memset(&dedup, 0, sizeof(dedup));

	/* 1. Scan legacy libusb0.sys devices (100% backward compatible) */
	for (i = 0; i < LIBUSBW1_MAX_DEVICES; i++) {
		libusb_request req;
		char dpath[LIBUSBW1_PATH_MAX];
		HANDLE handle;
		unsigned char buf[IUSB_DESC_TYPE_DEVICE_SIZE];
		unsigned int nep10 = 0xffff;

		_snprintf(dpath, LIBUSBW1_PATH_MAX - 1,"\\\\.\\libusb0-%04d", i+1);
		dpath[LIBUSBW1_PATH_MAX - 1] = '\0';
		if (i < 16) 	/* Suppress messages on unlikely ports */
			a1logd(p->log, 6, "usb_get_paths opening device '%s'\n",dpath);

		if ((handle = CreateFile(dpath, 0, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED,
		                                                    NULL)) == INVALID_HANDLE_VALUE) {
#ifdef DEBUG
			a1logd(p->log, 8, "usb_get_paths failed to open device '%s'\n",dpath);
#endif
			continue;
		}

		/* Set kernel message debug */
		if (p->log->debug >= 6) {
			req.debug.level = LIBUSB_DEBUG_MAX;
			req.timeout = LIBUSBW1_DEFAULT_TIMEOUT;
			if (do_sync_io(handle, LIBUSB_IOCTL_SET_DEBUG_LEVEL,
				&req, sizeof(libusb_request), NULL, 0, NULL)) {
				a1logd(p->log, 1, "usb_get_paths: failed to set driver log leve\n");
			} else {
				a1logd(p->log, 1, "usb_get_paths: turned on kernel debug messages\n");
			}
		}

		/* Read the device descriptor */
		req.descriptor.type        = IUSB_DESC_TYPE_DEVICE;
		req.descriptor.recipient   = IUSB_REQ_RECIP_DEVICE;
		req.descriptor.index       = 0;
		req.descriptor.language_id = 0;
		req.timeout                = LIBUSBW1_DEFAULT_TIMEOUT;
		
		if (do_sync_io(handle, LIBUSB_IOCTL_GET_DESCRIPTOR, 
			                &req, sizeof(libusb_request), 
			                buf, IUSB_DESC_TYPE_DEVICE_SIZE, &retsz) != ICOM_OK
			                                     || retsz != IUSB_DESC_TYPE_DEVICE_SIZE) {
			a1logd(p->log, 1, "usb_get_paths: failed to read device descriptor '%s'\n",dpath);
			CloseHandle(handle);
			continue;
		}

		/* Extract the vid and pid */ 	
		vid = buf2ushort(buf + 8);
		pid = buf2ushort(buf + 10);
		nconfig = buf[17];
		
		a1logd(p->log, 6, "usb_get_paths: checking vid 0x%04x, pid 0x%04x\n",vid,pid);

		/* Do a preliminary match */
		if ((itype = inst_usb_match(vid, pid, 0)) == instUnknown) {
			a1logd(p->log, 6 , "usb_get_paths: instrument not reconized\n");
			CloseHandle(handle);
			continue;
		}

		/* Allocate an idevice so that we can fill in the end point information */
		if ((usbd = (struct usb_idevice *) calloc(sizeof(struct usb_idevice), 1)) == NULL) {
			a1loge(p->log, ICOM_SYS, "usb_get_paths: calloc failed!\n");
			CloseHandle(handle);
			return ICOM_SYS;
		}

		usbd->is_winusb = 0;
		usbd->nconfig = nconfig;
		usbd->handle = INVALID_HANDLE_VALUE;
		
		/* Read the configuration descriptors looking for the first configuration, first interface, */
		/* and extract the number of end points for each configuration */
		for (configix = 0; configix < nconfig; configix++) {
			int configno, totlen;
			unsigned char *buf2, *bp, *zp;
			unsigned int ninfaces, nep;
			int ifaceno = 0;

			/* Read the configuration descriptor */
			req.descriptor.type        = IUSB_DESC_TYPE_CONFIG;
			req.descriptor.recipient   = IUSB_REQ_RECIP_DEVICE;
			req.descriptor.index       = configix;
			req.descriptor.language_id = 0;
			req.timeout                = LIBUSBW1_DEFAULT_TIMEOUT;
			
			if ((rv = do_sync_io(handle, LIBUSB_IOCTL_GET_DESCRIPTOR, 
				                &req, sizeof(libusb_request), 
				                buf, IUSB_DESC_TYPE_CONFIG_SIZE, &retsz)) != ICOM_OK
				                                     || retsz != IUSB_DESC_TYPE_CONFIG_SIZE) {
				a1logd(p->log, 1, "usb_get_paths: failed to read configix  %d descriptor\n",configix);
				free(usbd);
				usbd = NULL;
				CloseHandle(handle);
				break;
			}
			nifce = buf[4];      	/* number of interfaces */
			configno = buf[5];		/* Configuration number */

			if (configno != 1)
				continue;

			if ((totlen = buf2ushort(buf + 2)) < 6) {
				a1logd(p->log, 1, "usb_get_paths: '%s' config desc size strange\n",dpath);
				free(usbd);
				usbd = NULL;
				CloseHandle(handle);
				break;
			}
			if ((buf2 = calloc(1, totlen)) == NULL) {
				a1loge(p->log, ICOM_SYS, "usb_get_paths: calloc of descriptor failed!\n");
				free(usbd);
				CloseHandle(handle);
				return ICOM_SYS;
			}
			
			/* Read the whole configuration descriptor */
			req.descriptor.type        = IUSB_DESC_TYPE_CONFIG;
			req.descriptor.recipient   = IUSB_REQ_RECIP_DEVICE;
			req.descriptor.index       = configix;
			req.descriptor.language_id = 0;
			req.timeout                = LIBUSBW1_DEFAULT_TIMEOUT;
			
			if (do_sync_io(handle, LIBUSB_IOCTL_GET_DESCRIPTOR, 
				                &req, sizeof(libusb_request), 
				                buf2, totlen, &retsz) != ICOM_OK
				                                     || retsz != totlen) {
				a1logd(p->log, 1, "usb_get_paths: failed to read all configix %d descriptor\n",configix);
				free(buf2);
				free(usbd);
				usbd = NULL;
				CloseHandle(handle);
				break;
			}

			bp = buf2 + buf2[0];	/* Skip coniguration tag */
			zp = buf2 + totlen;		/* Past last bytes */

			/* We are at the first configuration. */
			/* Just read tags and keep track of where we are */
			ninfaces = 0;
			nep = 0;
			usbd->nifce = buf2[4];				/* number of interfaces */
			usbd->config = configno = buf2[5];	/* this configuration */
			for (; bp < zp && bp[0] > 0; bp += bp[0]) {
				if ((bp + 1) >= zp)
					break;			/* Hmm - bodgy, give up */
				if (bp[1] == IUSB_DESC_TYPE_INTERFACE) {
					ninfaces++;
					if ((bp + 2) >= zp)
						break;			/* Hmm - bodgy, give up */
					ifaceno = bp[2];	/* Get bInterfaceNumber */
				} else if (bp[1] == IUSB_DESC_TYPE_ENDPOINT) {
					nep++;
					if ((bp + 5) >= zp)
						break;			/* Hmm - bodgy */
					/* At first config - */
					/* record current nep and end point details */
					if (configno == 1) {
						int ad = bp[2];
						nep10 = nep;
						usbd->EPINFO(ad).valid = 1;
						usbd->EPINFO(ad).addr = ad;
						usbd->EPINFO(ad).packetsize = buf2ushort(bp + 4);
						usbd->EPINFO(ad).type = bp[3] & IUSB_ENDPOINT_TYPE_MASK;
						usbd->EPINFO(ad).interface = ifaceno;
						a1logd(p->log, 6, "set ep ad 0x%x packetsize %d type %d\n",ad,usbd->EPINFO(ad).packetsize,usbd->EPINFO(ad).type);
					}
				}
				/* Ignore other tags */
			}
			free(buf2);
		}
		if (usbd == NULL)
			continue;
		if (nep10 == 0xffff) {			/* Hmm. Failed to find number of end points */
			a1logd(p->log, 1, "usb_get_paths: failed to find number of end points\n");
			free(usbd);
			CloseHandle(handle);
			continue;
		}

		/* Check that we have an up to date kernel driver */
		req.timeout = LIBUSBW1_DEFAULT_TIMEOUT;
		if (do_sync_io(handle, LIBUSB_IOCTL_GET_VERSION, 
			                &req, sizeof(libusb_request), 
			                &req, sizeof(libusb_request), &retsz) != ICOM_OK
			                                     || retsz != sizeof(libusb_request)) {
			a1logd(p->log, 1, "usb_get_paths: failed to read driver version info\n");
			free(usbd);
			CloseHandle(handle);
			continue;
		}
		if (req.version.major < 1
		 || req.version.major == 1 && (req.version.minor < 2
         || req.version.minor == 2 && req.version.micro < 6)) {
			a1loge(p->log, ICOM_VER, "usb_get_paths: Must update %s System Driver to latest version!\n",inst_name(itype));
			free(usbd);
			CloseHandle(handle);
			return ICOM_VER;
		}
		CloseHandle(handle);

		/* Found a known instrument ? */
		if ((itype = inst_usb_match(vid, pid, nep10)) != instUnknown) {
			char pname[400];

			a1logd(p->log, 1, "usb_get_paths: found instrument vid 0x%04x, pid 0x%04x\n",vid,pid);

			/* Create a path/identification */
			sprintf(pname,"%s (%s)", dpath + 4, inst_name(itype));

			if ((usbd->dpath = _strdup(dpath)) == NULL) {
				a1loge(p->log, ICOM_SYS, "usb_get_paths: strdup path failed!\n");
				free(usbd);
				return ICOM_SYS;
			}

			if (dedup.n_libusb < 64) {
				dedup.libusb_vids[dedup.n_libusb] = vid;
				dedup.libusb_pids[dedup.n_libusb] = pid;
				dedup.n_libusb++;
			}

			/* Add the path and ep info to the list */
			if ((rv = p->add_usb(p, pname, vid, pid, nep10, usbd, itype)) != ICOM_OK)
				return rv;
		} else {
			free(usbd);
		}
	}

	/* 2. Scan native Windows WinUSB devices (winusb.dll + SetupAPI) */
	if (init_winusb()) {
		size_t g;
		for (g = 0; g < sizeof(g_known_winusb_guids) / sizeof(g_known_winusb_guids[0]); g++) {
			if ((rv = enum_winusb_for_guid(p, &g_known_winusb_guids[g], &dedup)) != ICOM_OK)
				return rv;
		}
		if ((rv = enum_winusb_custom_guids(p, &dedup)) != ICOM_OK)
			return rv;
	}

	return ICOM_OK;
}


/* Copy usb_idevice contents from icompaths to icom */
/* return icom error */
int usb_copy_usb_idevice(icoms *d, icompath *s) {
	int i;
	if (s->usbd == NULL) { 
		d->usbd = NULL;
		return ICOM_OK;
	}
	if ((d->usbd = calloc(sizeof(struct usb_idevice), 1)) == NULL) {
		a1loge(d->log, ICOM_SYS, "usb_copy_usb_idevice: malloc\n");
		return ICOM_SYS;
	}
	if ((d->usbd->dpath = _strdup(s->usbd->dpath)) == NULL) {
		a1loge(d->log, ICOM_SYS, "usb_copy_usb_idevice: malloc\n");
		free(d->usbd);
		d->usbd = NULL;
		return ICOM_SYS;
	}
	d->usbd->is_winusb = s->usbd->is_winusb;
	d->usbd->handle = INVALID_HANDLE_VALUE;
	/* Copy the current state & ep info */
	d->nconfig = s->usbd->nconfig;
	d->config = s->usbd->config;
	d->nifce = s->usbd->nifce;
	for (i = 0; i < 32; i++)
		d->ep[i] = s->usbd->ep[i];		/* Struct copy */
	return ICOM_OK;
}

/* Cleanup and then free a usb dev entry */
void usb_del_usb_idevice(struct usb_idevice *usbd) {

	if (usbd == NULL)
		return;

	if (usbd->dpath != NULL)
		free(usbd->dpath);
	free(usbd);
}

/* Cleanup any USB specific icoms state */
void usb_del_usb(icoms *p) {

	usb_del_usb_idevice(p->usbd);
}

/* Helper to resolve the WinUSB interface handle for a given interface index */
static PVOID get_winusb_iface_handle(icoms *p, int ifc) {
	if (p == NULL || p->usbd == NULL)
		return NULL;
	if (ifc >= 0 && ifc < 32 && p->usbd->winusb_handle[ifc] != NULL)
		return p->usbd->winusb_handle[ifc];
	return p->usbd->winusb_handle[0];
}

/* Close an open USB port */
/* If we don't do this, the port and/or the device may be left in an unusable state. */
void usb_close_port(icoms *p) {

	a1logd(p->log, 6, "usb_close_port: called\n");

	if (p->is_open && p->usbd != NULL) {
		int iface, rv;

		if (p->usbd->is_winusb) {
			for (iface = 31; iface >= 1; iface--) {
				if (p->usbd->winusb_handle[iface] != NULL) {
					pWinUsb_Free(p->usbd->winusb_handle[iface]);
					p->usbd->winusb_handle[iface] = NULL;
				}
			}
			if (p->usbd->winusb_handle[0] != NULL) {
				pWinUsb_Free(p->usbd->winusb_handle[0]);
				p->usbd->winusb_handle[0] = NULL;
			}
			if (p->usbd->handle != INVALID_HANDLE_VALUE && p->usbd->handle != NULL) {
				CloseHandle(p->usbd->handle);
				p->usbd->handle = INVALID_HANDLE_VALUE;
			}
			a1logd(p->log, 6, "usb_close_port(WinUSB): usb port has been freed and closed\n");
		} else {
			/* Release all the interfaces */
			for (iface = 0; iface < p->nifce; iface++) {
				libusb_request req;

				memset(&req, 0, sizeof(req));
				req.intf.interface_number = iface;
				req.timeout = LIBUSBW1_DEFAULT_TIMEOUT;

				do_sync_io(p->usbd->handle, LIBUSB_IOCTL_RELEASE_INTERFACE,
				                     &req, sizeof(libusb_request), NULL, 0, NULL);
			}

			/* Workaround for some bugs - reset device on close */
			if (p->uflags & icomuf_reset_before_close) {
				libusb_request req;

				memset(&req, 0, sizeof(req));
				req.timeout = LIBUSBW1_DEFAULT_TIMEOUT;

				if ((rv = do_sync_io(p->usbd->handle, LIBUSB_IOCTL_RESET_DEVICE,
				                     &req, sizeof(libusb_request), NULL, 0, NULL)) != ICOM_OK) {
					a1logd(p->log, 1, "usb_close_port: reset returned %d\n",rv);
				}
				msec_sleep(500);	/* Things foul up unless we wait for the reset... */
			}
			CloseHandle(p->usbd->handle);
			p->usbd->handle = INVALID_HANDLE_VALUE;

			a1logd(p->log, 6, "usb_close_port: usb port has been released and closed\n");
		}
	}
	p->is_open = 0;

	/* Find it and delete it from our static cleanup list */
	usb_delete_from_cleanup_list(p);
}

static void *urb_reaper(void *context);		/* Declare */

/* Open a USB port for all our uses. */
/* This always re-opens the port */
/* return icom error */
static int usb_open_port(
icoms *p,
int    config,		/* Configuration number */
int    wr_ep,		/* Write end point */
int    rd_ep,		/* Read end point */
icomuflags usbflags,/* Any special handling flags */
int retries,		/* > 0 if we should retry set_configuration (100msec) */ 
char **pnames		/* List of process names to try and kill before opening */
) {
	int tries = 0;
	a1logd(p->log, 8, "usb_open_port: Make sure USB port is open, tries %d\n",retries);

	if (p->is_open)
		p->close_port(p);

	/* Make sure the port is open */
	if (!p->is_open) {
		int rv, i, iface;
		kkill_nproc_ctx *kpc = NULL;
		OSVERSIONINFO osver;

		if (config != 1) {
			/* Nothing currently needs it, so we haven't implemented it yet... */
			a1loge(p->log, ICOM_NOTS, "usb_open_port: native driver cant handle config %d\n",config);
			return ICOM_NOTS;
		}

		if (p->usbd->is_winusb) {
			if (!init_winusb())
				return ICOM_SYS;

			for (tries = 0; retries >= 0; retries--, tries++) {
				a1logd(p->log, 8, "usb_open_port(WinUSB): About to open '%s'\n", p->usbd->dpath);
				if (tries > 0)
					msec_sleep(77);

				p->usbd->handle = CreateFileA(p->usbd->dpath,
				                              GENERIC_READ | GENERIC_WRITE,
				                              FILE_SHARE_READ | FILE_SHARE_WRITE,
				                              NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
				if (p->usbd->handle == INVALID_HANDLE_VALUE) {
					a1logd(p->log, 8, "usb_open_port(WinUSB): CreateFile '%s' failed (%lu)\n",
					       p->usbd->dpath, GetLastError());
					if (retries <= 0) {
						a1logw(p->log, "usb_open_port(WinUSB): open '%s' failed (%lu) (Device being used ?)\n",
						       p->usbd->dpath, GetLastError());
						return ICOM_SYS;
					}
					continue;
				}

				if (!pWinUsb_Initialize(p->usbd->handle, &p->usbd->winusb_handle[0])) {
					DWORD werr = GetLastError();
					CloseHandle(p->usbd->handle);
					p->usbd->handle = INVALID_HANDLE_VALUE;
					a1logd(p->log, 8, "usb_open_port(WinUSB): WinUsb_Initialize failed (%lu)\n", werr);
					if (retries <= 0) {
						a1logw(p->log, "usb_open_port(WinUSB): WinUsb_Initialize failed (%lu)\n", werr);
						return ICOM_SYS;
					}
					continue;
				}

				p->uflags = usbflags;
				break;
			}

			p->cconfig = 1;

			/* Claim any associated interfaces (1 .. nifce-1) */
			if (pWinUsb_GetAssociatedInterface != NULL) {
				for (iface = 1; iface < p->nifce && iface < 32; iface++) {
					if (!pWinUsb_GetAssociatedInterface(p->usbd->winusb_handle[0],
					                                    (UCHAR)(iface - 1),
					                                    &p->usbd->winusb_handle[iface])) {
						a1logd(p->log, 2, "usb_open_port(WinUSB): GetAssociatedInterface(%d) returned %lu\n",
						       iface - 1, GetLastError());
					}
				}
			}

			/* Ensure IN endpoints allow partial/short packet reads cleanly */
			for (i = 0; i < 32; i++) {
				if (!p->ep[i].valid)
					continue;
				if ((p->ep[i].addr & IUSB_ENDPOINT_DIR_MASK) == IUSB_ENDPOINT_IN) {
					UCHAR allowPartial = 1;
					PVOID wh = get_winusb_iface_handle(p, p->ep[i].interface);
					if (wh != NULL) {
						pWinUsb_SetPipePolicy(wh, (UCHAR)p->ep[i].addr,
						                      WINUSB_ALLOW_PARTIAL_READS, sizeof(UCHAR), &allowPartial);
					}
				}
			}

			/* Clear any errors unless instrument requested icomuf_no_open_clear */
			if (!(p->uflags & icomuf_no_open_clear)) {
				for (i = 0; i < 32; i++) {
					if (!p->ep[i].valid)
						continue;
					p->usb_clearhalt(p, p->ep[i].addr);
				}
			}

			p->wr_ep = wr_ep;
			p->rd_ep = rd_ep;
			p->rd_qa = p->EPINFO(rd_ep).packetsize;
			if (p->rd_qa == 0)
				p->rd_qa = 8;
			p->is_open = 1;
			a1logd(p->log, 8, "usb_open_port(WinUSB): USB port is now open\n");

			usb_install_signal_handlers(p);
			return ICOM_OK;
		}

		/* Legacy libusb0.sys open path */
		for (tries = 0; retries >= 0; retries--, tries++) {

			a1logd(p->log, 8, "usb_open_port: About to open USB port '%s'\n",p->usbd->dpath);

			if (tries > 0) {
				msec_sleep(77);
			}

			if ((p->usbd->handle = CreateFile(p->usbd->dpath, 0, 0, NULL, OPEN_EXISTING,
				             FILE_FLAG_OVERLAPPED, NULL)) == INVALID_HANDLE_VALUE) {
				a1logd(p->log, 8, "usb_open_port: open '%s' config %d failed (%d) (Device being used ?)\n",p->usbd->dpath,config,GetLastError());
				if (retries <= 0) {
					if (kpc != NULL) {
						if (kpc->th->result < 0)
							a1logw(p->log, "usb_open_port: killing competing processes failed\n");
						kpc->del(kpc); 
					}
					a1logw(p->log, "usb_open_port: open '%s' config %d failed (%d) (Device being used ?)\n",p->usbd->dpath,config,GetLastError());
					return ICOM_SYS;
				}
				continue;
			} else if (p->debug)
				a1logd(p->log, 2, "usb_open_port: open port '%s' succeeded\n",p->usbd->dpath);

			p->uflags = usbflags;

			/* We're done */
			break;
		}

		if (kpc != NULL)
			kpc->del(kpc); 

		osver.dwOSVersionInfoSize = sizeof(OSVERSIONINFO);
		osver.dwMajorVersion = 5;
		GetVersionEx(&osver);
		if (osver.dwMajorVersion >= 6 && osver.dwMinorVersion >= 2) {
			p->cconfig = 0;		/* Need to do set_congfig(1) on Win8 */
		} else {
			p->cconfig = 1;		/* Set by default to config 1 */
		}

		if (p->cconfig != config) {
			libusb_request req;

			memset(&req, 0, sizeof(libusb_request));
			req.configuration.configuration = config;
			req.timeout = LIBUSBW1_DEFAULT_TIMEOUT;
		
			if ((rv = do_sync_io(p->usbd->handle, LIBUSB_IOCTL_SET_CONFIGURATION, 
			                     &req, sizeof(libusb_request), NULL, 0, NULL)) != ICOM_OK) {
		
				a1loge(p->log, rv, "usb_open_port: Setting port '%s' to config %d failed with %d\n",p->usbd->dpath,config,rv);
				return ICOM_SYS;
			}
			p->cconfig = config;
			a1logd(p->log, 6, "usb_open_port: set config %d OK\n",config);
		}

		/* Claim all the interfaces */
		for (iface = 0; iface < p->nifce; iface++) {
			libusb_request req;

			memset(&req, 0, sizeof(libusb_request));
			req.intf.interface_number = iface;
			req.timeout = LIBUSBW1_DEFAULT_TIMEOUT;
		
			if ((rv = do_sync_io(p->usbd->handle, LIBUSB_IOCTL_CLAIM_INTERFACE, 
			                     &req, sizeof(libusb_request), NULL, 0, NULL)) != ICOM_OK) {
		
				a1loge(p->log, rv, "usb_open_port: Claiming USB port '%s' interface %d failed with %d\n",p->usbd->dpath,iface,rv);
				return ICOM_SYS;
			}
		}

		/* Clear any errors */
		/* (Some I/F seem to hang if we do this, some seem to hang if we don't !) */
		if (!(p->uflags & icomuf_no_open_clear)) {
			for (i = 0; i < 32; i++) {
				if (!p->ep[i].valid)
					continue;
				p->usb_clearhalt(p, p->ep[i].addr); 
			}
		}

		/* Set "serial" coms values */
		p->wr_ep = wr_ep;
		p->rd_ep = rd_ep;
		p->rd_qa = p->EPINFO(rd_ep).packetsize;
		if (p->rd_qa == 0)
			p->rd_qa = 8;
		a1logd(p->log, 8, "usb_open_port: 'serial' read quanta = packet size = %d\n",p->rd_qa);

		p->is_open = 1;
		a1logd(p->log, 8, "usb_open_port: USB port is now open\n");
	}

	/* Install the cleanup signal handlers, and add to our cleanup list */
	usb_install_signal_handlers(p);

	return ICOM_OK;
}

/*  -------------------------------------------------------------- */

/* Our universal (non-control pipe) USB transfer function, used for rd/wr. */
/* It appears that we may return a timeout with valid characters. */
static int icoms_usb_transaction(
	icoms *p,
	usb_cancelt *cancelt,		/* if !NULL, allows signalling another thread that op has started */
	int *transferred,
	icom_usb_trantype ttype,	/* transfer type */
	unsigned char endpoint,		/* 0x80 for control write, 0x00 for control read */
	unsigned char *buffer,
	int length,					/* Length to write/expected length to read */
	unsigned int timeout		/* In msec */
) {
	int rv = ICOM_OK;
	int dirw = (endpoint & IUSB_ENDPOINT_DIR_MASK) == IUSB_ENDPOINT_OUT ? 1 : 0;
	libusb_request req;
	OVERLAPPED olaps;
	DWORD xlength = 0;			/* Transferred length */
	winusb_cancel_ctx wcancel;

	if (transferred != NULL)
		*transferred = 0;

	if (ttype != icom_usb_trantype_interrutpt
	 && ttype != icom_usb_trantype_bulk) {
		/* We only handle interrupt & bulk, not control */
		return ICOM_SYS;
	}

	if (p == NULL || p->usbd == NULL)
		return ICOM_SYS;

	memset(&olaps, 0, sizeof(olaps));
	if ((olaps.hEvent = CreateEvent(NULL, TRUE, FALSE, NULL)) == NULL)
		return ICOM_SYS;

	in_usb_rw++;
	a1logd(p->log, 8, "icoms_usb_transaction: req type 0x%x ep 0x%x size %d\n",ttype,endpoint,length);

	if (p->usbd->is_winusb) {
		PVOID wh = get_winusb_iface_handle(p, p->EPINFO(endpoint).interface);
		BOOL ok;

		if (wh == NULL) {
			rv = ICOM_SYS;
			goto done;
		}

		wcancel.iface_handle = wh;
		wcancel.dev_handle = p->usbd->handle;
		wcancel.olap = &olaps;
		wcancel.endpoint = endpoint;

		ok = dirw ? pWinUsb_WritePipe(wh, endpoint, buffer, (ULONG)length, &xlength, &olaps)
		          : pWinUsb_ReadPipe(wh, endpoint, buffer, (ULONG)length, &xlength, &olaps);
		if (!ok) {
			DWORD werr = GetLastError();
			if (werr != ERROR_IO_PENDING) {
				rv = (werr == ERROR_SEM_TIMEOUT) ? ICOM_TO : (dirw ? ICOM_USBW : ICOM_USBR);
				goto done;
			}

			if (cancelt != NULL) {
				amutex_lock(cancelt->cmtx);
				cancelt->hcancel = (void *)&wcancel;
				cancelt->state = 1;
				amutex_unlock(cancelt->condx);
				amutex_unlock(cancelt->cmtx);
			}

			if (WaitForSingleObject(olaps.hEvent, timeout > 0 ? timeout : INFINITE) == WAIT_TIMEOUT) {
				if (pCancelIoEx != NULL)
					pCancelIoEx(p->usbd->handle, &olaps);
				pWinUsb_AbortPipe(wh, endpoint);
				rv = ICOM_TO;
			}

			if (!pWinUsb_GetOverlappedResult(wh, &olaps, &xlength, TRUE)) {
				DWORD gerr = GetLastError();
				if (rv == ICOM_OK) {
					if (gerr == ERROR_SEM_TIMEOUT)
						rv = ICOM_TO;
					else if (gerr == ERROR_OPERATION_ABORTED)
						rv = ICOM_CANC;
					else
						rv = dirw ? ICOM_USBW : ICOM_USBR;
				}
			}
		}
		goto done;
	}

	/* Legacy libusb0.sys transaction */
	memset(&req, 0, sizeof(libusb_request));
	req.endpoint.endpoint = endpoint;

	if (!DeviceIoControl(p->usbd->handle, 
	                      dirw ? LIBUSB_IOCTL_INTERRUPT_OR_BULK_WRITE
	                      : LIBUSB_IOCTL_INTERRUPT_OR_BULK_READ,
	                      &req, sizeof(libusb_request), 
	                      buffer,
	                      length, &xlength, &olaps)) {
		if (GetLastError() != ERROR_IO_PENDING) {
			rv = dirw ? ICOM_USBW : ICOM_USBR;
			goto done;
		}

		if (cancelt != NULL) {
			amutex_lock(cancelt->cmtx);
			cancelt->hcancel = (void *)&endpoint;
			cancelt->state = 1;
			amutex_unlock(cancelt->condx);		/* Signal any thread waiting for IO start */
			amutex_unlock(cancelt->cmtx);
		}

		if (WaitForSingleObject(olaps.hEvent, timeout) == WAIT_TIMEOUT) {

			/* Cancel the operation, because it timed out */
			memset(&req, 0, sizeof(libusb_request));
			req.endpoint.endpoint = endpoint;
			req.timeout = LIBUSBW1_DEFAULT_TIMEOUT;
			do_sync_io(p->usbd->handle, LIBUSB_IOCTL_ABORT_ENDPOINT, 
				                   &req, sizeof(libusb_request), NULL, 0, NULL);
			rv = ICOM_TO;
		}

		if (!GetOverlappedResult(p->usbd->handle, &olaps, &xlength, TRUE)) {
			if (rv == ICOM_OK) {
				if (GetLastError() == ERROR_OPERATION_ABORTED)
					rv = ICOM_CANC;
				else
					rv = dirw ? ICOM_USBW : ICOM_USBR;
			}
		}
	}
done:;
	if (cancelt != NULL) {
		amutex_lock(cancelt->cmtx);
		cancelt->hcancel = (void *)NULL;
		if (cancelt->state == 0) {
			amutex_unlock(cancelt->condx);		/* Make sure this gets unlocked */
		}
		cancelt->state = 2;
		amutex_unlock(cancelt->cmtx);
	}

	CloseHandle(olaps.hEvent);

	if (transferred != NULL)
		*transferred = (int)xlength;

	/* The requested size wasn't transferred */
	if (rv == ICOM_OK && (int)xlength != length)
		rv |= ICOM_SHORT;

	if (in_usb_rw < 0)
		exit(0);

	in_usb_rw--;

	a1logd(p->log, 8, "coms_usb_transaction: returning err 0x%x and %d bytes\n",rv, xlength);

	return rv;
}


/* Our control message routine */
/* Return error icom error code */
static int icoms_usb_control_msg(
	icoms *p,
	int *transferred,
	int requesttype,
	int request,
	int value,
	int index,
	unsigned char *bytes,
	int size, 
	int timeout
) {
	int rv = ICOM_OK;
	int dirw = (requesttype & IUSB_REQ_DIR_MASK) == IUSB_REQ_HOST_TO_DEV ? 1 : 0;
	libusb_request req;
	unsigned char *obuf = (unsigned char *)&req;
	int osize = sizeof(libusb_request);
	unsigned char *ibuf = bytes;
	int isize = size;
	int ioctl = 0;
	int retsz = 0;

	a1logd(p->log, 8, "icoms_usb_control_msg: type 0x%x req 0x%x size %d\n",requesttype,request,size);

	if (transferred != NULL)
		*transferred = 0;

	if (p == NULL || p->usbd == NULL)
		return ICOM_SYS;

	/* Native WinUSB control transfer path */
	if (p->usbd->is_winusb) {
		PVOID wh = p->usbd->winusb_handle[0];
		AGY_WINUSB_SETUP_PACKET spkt;
		OVERLAPPED olaps;
		DWORD xlength = 0;
		ULONG to_ms;
		BOOL ok;

		if (wh == NULL)
			return ICOM_SYS;

		/* Handle standard USB requests intercepted by WinUSB */
		if ((requesttype & IUSB_REQ_TYPE_MASK) == IUSB_REQ_TYPE_STANDARD) {
			if (request == IUSB_REQ_GET_DESCRIPTOR && !dirw) {
				if (!pWinUsb_GetDescriptor(wh, (UCHAR)((value >> 8) & 0xff), (UCHAR)(value & 0xff),
				                           (USHORT)(index & 0xffff), bytes, (ULONG)size, &xlength)) {
					return ICOM_USBR;
				}
				if (transferred != NULL)
					*transferred = (int)xlength;
				if ((int)xlength != size)
					rv |= ICOM_SHORT;
				return rv;
			} else if (request == IUSB_REQ_SET_CONFIGURATION && dirw) {
				return (value == 1) ? ICOM_OK : ICOM_NOTS;
			} else if (request == IUSB_REQ_SET_INTERFACE && dirw && pWinUsb_SetCurrentAlternateSetting != NULL) {
				PVOID iwh = get_winusb_iface_handle(p, index & 0xff);
				return pWinUsb_SetCurrentAlternateSetting(iwh, (UCHAR)(value & 0xff)) ? ICOM_OK : ICOM_USBW;
			} else if (request == IUSB_REQ_GET_INTERFACE && !dirw && size >= 1 && bytes != NULL
			        && pWinUsb_GetCurrentAlternateSetting != NULL) {
				PVOID iwh = get_winusb_iface_handle(p, index & 0xff);
				if (!pWinUsb_GetCurrentAlternateSetting(iwh, bytes))
					return ICOM_USBR;
				if (transferred != NULL)
					*transferred = 1;
				if (size != 1)
					rv |= ICOM_SHORT;
				return rv;
			} else if (request == IUSB_REQ_CLEAR_FEATURE
			        && (requesttype & IUSB_REQ_RECIP_MASK) == IUSB_REQ_RECIP_ENDPOINT
			        && value == IUSB_FEATURE_EP_HALT) {
				return p->usb_clearhalt(p, index & 0xff);
			}
		}

		if ((requesttype & IUSB_REQ_RECIP_MASK) == IUSB_REQ_RECIP_INTERFACE) {
			wh = get_winusb_iface_handle(p, index & 0xff);
		}

		to_ms = (timeout > 0) ? (ULONG)timeout : LIBUSBW1_DEFAULT_TIMEOUT;
		pWinUsb_SetPipePolicy(wh, 0x00, WINUSB_PIPE_TRANSFER_TIMEOUT, sizeof(ULONG), &to_ms);

		spkt.RequestType = (UCHAR)(requesttype & 0xff);
		spkt.Request     = (UCHAR)(request & 0xff);
		spkt.Value       = (USHORT)(value & 0xffff);
		spkt.Index       = (USHORT)(index & 0xffff);
		spkt.Length      = (USHORT)(size & 0xffff);

		memset(&olaps, 0, sizeof(olaps));
		if ((olaps.hEvent = CreateEvent(NULL, TRUE, FALSE, NULL)) == NULL)
			return ICOM_SYS;

		ok = pWinUsb_ControlTransfer(wh, spkt, (size > 0) ? bytes : NULL,
		                             (ULONG)size, &xlength, &olaps);
		if (!ok) {
			DWORD werr = GetLastError();
			if (werr != ERROR_IO_PENDING) {
				CloseHandle(olaps.hEvent);
				return (werr == ERROR_SEM_TIMEOUT) ? ICOM_TO : (dirw ? ICOM_USBW : ICOM_USBR);
			}

			if (WaitForSingleObject(olaps.hEvent, timeout > 0 ? (DWORD)(timeout + 100) : INFINITE) == WAIT_TIMEOUT) {
				if (pCancelIoEx != NULL)
					pCancelIoEx(p->usbd->handle, &olaps);
				pWinUsb_AbortPipe(wh, 0x00);
				rv = ICOM_TO;
			}

			if (!pWinUsb_GetOverlappedResult(wh, &olaps, &xlength, TRUE)) {
				DWORD gerr = GetLastError();
				if (rv == ICOM_OK) {
					if (gerr == ERROR_SEM_TIMEOUT)
						rv = ICOM_TO;
					else if (gerr == ERROR_OPERATION_ABORTED)
						rv = ICOM_CANC;
					else
						rv = dirw ? ICOM_USBW : ICOM_USBR;
				}
			}
		}

		CloseHandle(olaps.hEvent);
		retsz = (int)xlength;
		if (transferred != NULL)
			*transferred = retsz;
		if (rv == ICOM_OK && retsz != size)
			rv |= ICOM_SHORT;

		a1logd(p->log, 8, "icoms_usb_control_msg(WinUSB): returning err 0x%x and %d bytes\n", rv, retsz);
		return rv;
	}

	/* Legacy libusb0.sys control message path */
	memset(&req, 0, sizeof(libusb_request));
	req.timeout = timeout;

	/* We need to treat each request type as a different IOCTL */
	switch (requesttype & IUSB_REQ_TYPE_MASK) {

		case IUSB_REQ_TYPE_STANDARD:

			switch (request) {
				case IUSB_REQ_GET_STATUS:
					req.status.recipient = requesttype & IUSB_REQ_RECIP_MASK;
					req.status.index = index;
					ioctl = LIBUSB_IOCTL_GET_STATUS;
					break;

				case IUSB_REQ_CLEAR_FEATURE:
					req.feature.recipient = requesttype & IUSB_REQ_RECIP_MASK;
					req.feature.feature = value;
					req.feature.index = index;
					ioctl = LIBUSB_IOCTL_CLEAR_FEATURE;
					break;

				case IUSB_REQ_SET_FEATURE:
					req.feature.recipient = requesttype & IUSB_REQ_RECIP_MASK;
					req.feature.feature = value;
					req.feature.index = index;
					ioctl = LIBUSB_IOCTL_SET_FEATURE;
					break;

				case IUSB_REQ_GET_DESCRIPTOR:
					req.descriptor.recipient = requesttype & IUSB_REQ_RECIP_MASK;
					req.descriptor.type = (value >> 8) & 0xFF;
					req.descriptor.index = value & 0xFF;
					req.descriptor.language_id = index;
					ioctl = LIBUSB_IOCTL_GET_DESCRIPTOR;
					break;

				case IUSB_REQ_SET_DESCRIPTOR:
					req.descriptor.recipient = requesttype & IUSB_REQ_RECIP_MASK;
					req.descriptor.type = (value >> 8) & 0xFF;
					req.descriptor.index = value & 0xFF;
					req.descriptor.language_id = index;
					ioctl = LIBUSB_IOCTL_SET_DESCRIPTOR;
					break;

				case IUSB_REQ_GET_CONFIGURATION:
					ioctl = LIBUSB_IOCTL_GET_CONFIGURATION;
					break;

				case IUSB_REQ_SET_CONFIGURATION:
					req.configuration.configuration = value;
					ioctl = LIBUSB_IOCTL_SET_CONFIGURATION;
					break;

				case IUSB_REQ_GET_INTERFACE:
					req.intf.interface_number = index;
					ioctl = LIBUSB_IOCTL_GET_INTERFACE;
					break;

				case IUSB_REQ_SET_INTERFACE:
					req.intf.interface_number = index;
					req.intf.altsetting_number = value;
					ioctl = LIBUSB_IOCTL_SET_INTERFACE;
					break;

				default:
					return ICOM_SYS; 
			}
			break;

		case IUSB_REQ_TYPE_VENDOR:
		case IUSB_REQ_TYPE_CLASS:

			req.vendor.type = (requesttype & IUSB_REQ_TYPE_MASK) >> IUSB_REQ_TYPE_SHIFT;
			req.vendor.recipient = requesttype & IUSB_REQ_RECIP_MASK;
			req.vendor.request = request;
			req.vendor.value = value;
			req.vendor.index = index;

			if (dirw)
				ioctl = LIBUSB_IOCTL_VENDOR_WRITE;
			else
				ioctl = LIBUSB_IOCTL_VENDOR_READ;
			break;

		case IUSB_REQ_TYPE_RESERVED:
		default:
			return ICOM_SYS;
	}

	/* If we're writing the data, append it to the req */
	if (dirw) {
		osize = sizeof(libusb_request) + size;
		if ((obuf = calloc(1, osize)) == NULL) {
			a1loge(p->log, ICOM_SYS, "icoms_usb_control_msg: calloc failed\n");
			return ICOM_SYS;
		}

		memcpy(obuf, &req, sizeof(libusb_request));
		if (size > 0 && bytes != NULL)
			memcpy(obuf + sizeof(libusb_request), bytes, size);
		ibuf = NULL;
		isize = 0;
	}

	if ((rv = do_sync_io(p->usbd->handle, ioctl, obuf, osize, ibuf, isize, &retsz))
		                                                                     != ICOM_OK) {
		if (dirw)
			free(obuf);
		return rv;
	}

	if (dirw) {
		free(obuf);
		retsz = size;
	}

	if (transferred != NULL)	/* Adjust for header size requested */
		*transferred = retsz;

	/* The requested size wasn't transferred */
	if (rv == ICOM_OK && retsz != size)
		rv |= ICOM_SHORT;

	a1logd(p->log, 8, "icoms_usb_control_msg: returning err 0x%x and %d bytes\n", rv, retsz);
	return rv;
}

/* Cancel i/o operation in another thread. */
int icoms_usb_cancel_io(
	icoms *p,
	usb_cancelt *cancelt
) {
	int rv = ICOM_OK;
	amutex_lock(cancelt->cmtx);
	if (cancelt->hcancel != NULL) {
		if (p != NULL && p->usbd != NULL && p->usbd->is_winusb) {
			winusb_cancel_ctx *wcancel = (winusb_cancel_ctx *)cancelt->hcancel;
			if (pCancelIoEx != NULL && wcancel->dev_handle != INVALID_HANDLE_VALUE)
				pCancelIoEx(wcancel->dev_handle, wcancel->olap);
			if (!pWinUsb_AbortPipe(wcancel->iface_handle, wcancel->endpoint)) {
				a1logd(p->log, 1, "icoms_usb_cancel_io(WinUSB): AbortPipe failed (%lu)\n", GetLastError());
				rv = ICOM_USBW;
			}
		} else {
			libusb_request req;

			memset(&req, 0, sizeof(libusb_request));
			req.endpoint.endpoint = *((unsigned char *)cancelt->hcancel);
			req.timeout = LIBUSBW1_DEFAULT_TIMEOUT;

			if ((rv = do_sync_io(p->usbd->handle, LIBUSB_IOCTL_ABORT_ENDPOINT,
					                   &req, sizeof(libusb_request), NULL, 0, NULL)) != ICOM_OK) {
				a1logd(p->log, 1, "icoms_usb_cancel_io: failed with 0x%x\n",rv);
			}
		}
	}
	amutex_unlock(cancelt->cmtx);

	return rv;
}

/* - - - - - - - - - - - - - - - - - - - - - - - - - */
/* Reset an end point data toggle to 0 */
int icoms_usb_resetep(
	icoms *p,
	int ep					/* End point address */
) {
	libusb_request req;
	int rv = ICOM_OK;

	if (p != NULL && p->usbd != NULL && p->usbd->is_winusb) {
		PVOID wh = get_winusb_iface_handle(p, p->EPINFO(ep).interface);
		if (wh == NULL || !pWinUsb_ResetPipe(wh, (UCHAR)ep)) {
			a1logd(p->log, 1, "icoms_usb_resetep(WinUSB) ep 0x%x failed (%lu)\n", ep, GetLastError());
			return ICOM_USBW;
		}
		return ICOM_OK;
	}

	memset(&req, 0, sizeof(libusb_request));
	req.endpoint.endpoint = ep;
	req.timeout = LIBUSBW1_DEFAULT_TIMEOUT;

	if ((rv = do_sync_io(p->usbd->handle, LIBUSB_IOCTL_RESET_ENDPOINT, &req, 
	                    sizeof(libusb_request), NULL, 0, NULL)) != ICOM_OK) {
		a1logd(p->log, 1, "icoms_usb_resetep failed with %d\n",rv);
		return rv;
	}
	return rv;
}

/* - - - - - - - - - - - - - - - - - - - - - - - - - */
/* Clear a halt on an end point */
/* (Actually does a resetep) */
int icoms_usb_clearhalt(
	icoms *p,
	int ep					/* End point address */
) {
	return icoms_usb_resetep(p, ep);
}
