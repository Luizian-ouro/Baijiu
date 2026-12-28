// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Registers hotkeys and prints what arrives.  hotkey.py presses the keys while this program, or a
 * Linux program, has the focus.  Commands on standard input, one per line:
 *
 *   reg ID MODIFIERS VKEY WINDOW   register a hotkey, for the window or (WINDOW is 0) for the thread
 *   unreg ID WINDOW
 *   focus                          activate the window
 *   state                          print which modifiers are pressed
 *   hook                           print what a keyboard hook gets
 *   child                          make the second window and give it the hotkey 20 (F7), then destroy it
 *   quit
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>

#ifndef MOD_NOREPEAT
#define MOD_NOREPEAT 0x4000
#endif

static HWND window;
static DWORD thread;

static DWORD WINAPI reader(void *arg)
{
	char line[100];

	while (fgets(line, sizeof(line), stdin))
		SendMessageA(window, WM_APP, 0, (LPARAM)line);
	PostThreadMessageA(thread, WM_QUIT, 0, 0);
	return 0;
}

static LRESULT CALLBACK hook_proc(int code, WPARAM wparam, LPARAM lparam)
{
	const KBDLLHOOKSTRUCT *info = (const KBDLLHOOKSTRUCT *)lparam;

	if (code == HC_ACTION)
		printf("hook %s %lx\n", info->flags & LLKHF_UP ? "up" : "down", info->vkCode);
	return CallNextHookEx(NULL, code, wparam, lparam);
}

static void command(const char *line)
{
	static const WORD keys[] = { VK_SHIFT, VK_CONTROL, VK_MENU, VK_LWIN, VK_RWIN };
	unsigned int id, mods, vkey, use_window, i;
	HWND child;
	BOOL ret;

	SetLastError(0);
	if (sscanf(line, "reg %u %x %x %u", &id, &mods, &vkey, &use_window) == 4) {
		ret = RegisterHotKey(use_window ? window : NULL, id, mods, vkey);
		printf("reg %d %lu\n", ret, ret ? 0 : GetLastError());
	} else if (sscanf(line, "unreg %u %u", &id, &use_window) == 2) {
		ret = UnregisterHotKey(use_window ? window : NULL, id);
		printf("unreg %d %lu\n", ret, ret ? 0 : GetLastError());
	} else if (!strncmp(line, "focus", 5)) {
		ShowWindow(window, SW_SHOW);
		printf("focus %d\n", SetForegroundWindow(window));
	} else if (!strncmp(line, "state", 5)) {
		printf("state");
		for (i = 0; i < ARRAYSIZE(keys); i++)
			if (GetAsyncKeyState(keys[i]) & 0x8000)
				printf(" %x", keys[i]);
		printf("\n");
	} else if (!strncmp(line, "hook", 4)) {
		printf("hook %d\n", SetWindowsHookExA(WH_KEYBOARD_LL, hook_proc, GetModuleHandleA(NULL), 0) != NULL);
	} else if (!strncmp(line, "child", 5)) {
		child = CreateWindowA("static", "child", WS_POPUP, 0, 0, 10, 10, HWND_MESSAGE, NULL, NULL, NULL);
		ret = RegisterHotKey(child, 20, 0, VK_F7);
		ret &= !RegisterHotKey(window, 21, 0, VK_F7);
		DestroyWindow(child);
		printf("child %d\n", ret);
	} else if (!strncmp(line, "quit", 4)) {
		PostQuitMessage(0);
	} else {
		printf("what?\n");
	}
}

static LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
	switch (msg) {
	case WM_APP:
		command((const char *)lparam);
		return 0;
	case WM_KEYDOWN:
	case WM_SYSKEYDOWN:
		printf("key down %lx\n", (unsigned long)wparam);
		break;
	case WM_KEYUP:
	case WM_SYSKEYUP:
		printf("key up %lx\n", (unsigned long)wparam);
		break;
	case WM_SYSCOMMAND:
		printf("syscommand %lx\n", (unsigned long)wparam);
		return 0;
	}
	return DefWindowProcA(hwnd, msg, wparam, lparam);
}

int main(int argc, char *argv[])
{
	WNDCLASSA class = { 0 };
	MSG msg;

	setvbuf(stdout, NULL, _IONBF, 0);
	class.lpfnWndProc = window_proc;
	class.lpszClassName = "hotkey";
	class.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
	RegisterClassA(&class);
	window = CreateWindowA("hotkey", argc > 1 ? argv[1] : "hotkey", WS_OVERLAPPEDWINDOW, 100, 100, 200, 100, NULL, NULL,
			       NULL, NULL);
	thread = GetCurrentThreadId();
	CloseHandle(CreateThread(NULL, 0, reader, NULL, 0, NULL));
	printf("ready\n");
	while (GetMessageA(&msg, NULL, 0, 0) > 0) {
		if (msg.message == WM_HOTKEY)
			printf("hotkey %d %x %x %d\n", (int)msg.wParam, LOWORD(msg.lParam), HIWORD(msg.lParam),
			       msg.hwnd == window);
		DispatchMessageA(&msg);
	}
	return 0;
}
