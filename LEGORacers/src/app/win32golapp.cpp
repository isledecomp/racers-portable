// [library:window] Rewritten on SDL3: window management, the message pump and
// display-mode switching are replaced (the Win32 originals live in the decompilation
// project); GolDP is linked directly instead of loaded via LoadLibrary. All
// platform-neutral logic is kept verbatim.

#include "app/win32golapp.h"

#include "app/golappeventhandler.h"
#include "core/gol.h"
#include "golerror.h"
#include "golfsutil.h"
#include "golstream.h"
#include "input/directinputmanager.h"
#include "input/mousedevice.h"
#include "render/golcommondrawstate.h"

#include <SDL3/SDL.h>
#include <miniwin/miniwinapp.h>
#include <miniwin/touch.h>
#include <mmsystem.h>
#include <stdio.h>
#include <string.h>

// GLOBAL: LEGORACERS 0x004c47e4
HINSTANCE g_hInstance;

// GLOBAL: LEGORACERS 0x004c47e8
HINSTANCE g_hPrevInstance;

DECOMP_SIZE_ASSERT(Win32GolApp, 0x944)

static SDL_Window* AppWindow(HWND p_hWnd)
{
	return reinterpret_cast<SDL_Window*>(p_hWnd);
}

// Alt+Enter handling swallows the Enter release that follows the toggle.
static bool g_suppressReturnUp;

// FUNCTION: LEGORACERS 0x004164d0
Win32GolApp::Win32GolApp()
{
	m_golLibrary = NULL;
	m_golExport = NULL;
	m_hWnd = 0;
	m_golBackendType = c_golBackendDP;
	m_windowMode = c_windowModeNone;
	m_hCursor = 0;
	m_fullscreenStyle = 0;
	m_windowedStyle = 0;
	m_windowStateChanging = FALSE;
	m_pollInput = 1;
}

// FUNCTION: LEGORACERS 0x00416580
Win32GolApp::~Win32GolApp()
{
	Destroy();
}

// FUNCTION: LEGORACERS 0x004165e0
void Win32GolApp::Initialize(const LegoChar* p_windowName, const LegoChar* p_fileName)
{
	if (m_flags & c_flagInitialized) {
		Destroy();
	}

	g_hashTable = &GolApp::GetHashTable();

	if (p_fileName) {
		AddFileSourcesFromList(p_fileName);
	}

	m_fullscreenStyle = WS_POPUP | WS_CLIPCHILDREN;
	m_windowedStyle = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;

	SDL_Window* window = nullptr;
	char title[128];
	SDL_strlcpy(title, p_windowName ? p_windowName : "LEGO Racers", sizeof(title));

	// Distinguish scripted test instances from the user's own window.
	const char* titleOverride = getenv("RACERS_WINDOW_TITLE");
	if (titleOverride && titleOverride[0]) {
		SDL_strlcpy(title, titleOverride, sizeof(title));
	}
	MiniwinApp_RunOnMainThread([&window, &title]() {
		// Create the window with the resolved backend's GL/GPU attributes. If that backend
		// cannot produce a window on this system (e.g. a saved OpenGL ES renderer choice on
		// a desktop with no ES driver), demote it and retry with the next usable backend so
		// a persisted renderer preference can never leave the game unable to open a window.
		for (;;) {
			SDL_GL_ResetAttributes();
			// HIGH_PIXEL_DENSITY: draw at the display's real pixel count on HiDPI screens so
			// --resolution native is truly native (no-op at ratio 1). Cursor math is point-space
			// (SDL_GetWindowSize), so unaffected; --resolution original opts out of the fill.
			Uint32 windowFlags =
				SDL_WINDOW_HIDDEN | SDL_WINDOW_HIGH_PIXEL_DENSITY | MiniwinBackend_PrepareWindowFlags();
#ifdef __EMSCRIPTEN__
			// RESIZABLE: the canvas fills the tab via CSS (100vw/vh) and SDL tracks that size on
			// resize. SDL's fill-document mode is unusable here (OffscreenCanvas under
			// PROXY_TO_PTHREAD). HIGH_PIXEL_DENSITY also sizes the canvas backing store.
			windowFlags |= SDL_WINDOW_RESIZABLE;
#endif
			window = SDL_CreateWindow(title, 640, 480, windowFlags);
			if (window || !MiniwinBackend_DemoteActiveBackend()) {
				break;
			}
		}
		if (window) {
			// The original hid the Win32 cursor over the client area (WM_SETCURSOR
			// with a NULL class cursor); the game draws its own pointer.
			SDL_HideCursor();
		}
	});

	m_hWnd = reinterpret_cast<HWND>(window);
	if (!m_hWnd) {
		GOL_FATALERROR_MESSAGE("Unable to create application window");
	}

	LoadGolLibrary();
	InitializeInput();
	m_golDrawState->SetWindowHandle(m_hWnd);
	m_lastFrameTimeMs = timeGetTime();
	m_windowMode = c_windowModeNone;
	m_flags |= c_flagInitialized;
}

// FUNCTION: LEGORACERS 0x004167b0
void Win32GolApp::ShutdownDisplay()
{
	m_displaySurface = 0;
	m_renderer = NULL;

	if (m_golDrawState && (m_golDrawState->GetFlags() & GolDrawState::c_flagCreated)) {
		m_golDrawState->DestroyDisplay();
	}

	m_flags &= ~c_flagDisplayActive;
}

// FUNCTION: LEGORACERS 0x004167e0
void Win32GolApp::Destroy()
{
	m_golBackendType = c_golBackendDP;
	ShutdownDisplay();

	if (m_hWnd) {
		SDL_Window* window = AppWindow(m_hWnd);
		MiniwinApp_RunOnMainThread([window]() { SDL_DestroyWindow(window); });
		m_hWnd = 0;
	}

	for (LegoU32 i = 0; i < sizeOfArray(m_fileSources); i++) {
		if (m_fileSources[i].GetStream()) {
			m_fileSources[i].Reset();
			m_files[i].Dispose();
		}
	}

	m_inputManager.Shutdown();
	UnloadGolLibrary();

	m_windowMode = c_windowModeNone;
	m_flags = 0;
}

// FUNCTION: LEGORACERS 0x00416860
void Win32GolApp::AddFileSourcesFromList(const LegoChar* p_fileList)
{
	if (!p_fileList) {
		return;
	}

	LegoChar* saved = new LegoChar[strlen(p_fileList) + 1];
	LegoChar* buffer = saved;

	if (buffer) {
		strcpy(buffer, p_fileList);

		while (buffer) {
			if (m_fileSourceCount >= sizeOfArray(m_fileSources)) {
				break;
			}

			LegoChar* newline = strchr(buffer, '\n');
			if (newline) {
				*newline = '\0';
			}

			if (!m_files[m_fileSourceCount].BufferedOpen(buffer, GolStream::c_modeRead, 0x8000)) {
				m_fileSources[m_fileSourceCount].AttachStream(&m_files[m_fileSourceCount]);
				m_fileSourceCount++;
			}

			if (!newline) {
				break;
			}
			buffer = newline + 1;
		}

		if (m_fileSourceCount > 0) {
			g_fileSourceCount = m_fileSourceCount;
			g_fileSources = m_fileSources;
		}

		delete[] saved;
	}
}

// FUNCTION: LEGORACERS 0x00416960
void Win32GolApp::LoadGolLibrary()
{
	GolImport golImport;

	// GolDP is linked into the application; the original selected between
	// GolGlide/GolSoft/GolD3D/GolDP DLLs at runtime here.
	m_golLibrary = reinterpret_cast<HMODULE>(1);

	CreateGolImport(&golImport);
	golImport.m_fatalErrorMessage = GolFatalErrorMessage;
	m_golExport = GolEntry(&golImport);
	m_golDrawState = m_golExport->GetDrawState();
}

// FUNCTION: LEGORACERS 0x00416a30
void Win32GolApp::UnloadGolLibrary()
{
	m_golDrawState = NULL;

	if (m_golLibrary) {
		GolExit();
		m_golLibrary = NULL;
	}
}

// FUNCTION: LEGORACERS 0x00416a90
void Win32GolApp::InitializeInput()
{
	m_inputManager.Initialize(g_hInstance, m_hWnd);
}

// FUNCTION: LEGORACERS 0x00416ab0
void Win32GolApp::ShutdownInput()
{
	m_inputManager.Shutdown();
}

// FUNCTION: LEGORACERS 0x00416ac0
void Win32GolApp::InitializeDisplayWithDevice(
	LegoU32 p_width,
	LegoU32 p_height,
	LegoU32 p_bpp,
	LegoU32 p_flags,
	const LegoChar* p_driverName,
	const LegoChar* p_deviceName
)
{
	m_golDrawState->SelectDevice(p_driverName, p_deviceName);
	InitializeDisplay(p_width, p_height, p_bpp, p_flags | c_flagDeviceSelected);
}

// Applies the current windowed/fullscreen state to the SDL window.
static void ApplyWindowMode(HWND p_hWnd, LegoBool32 p_fullscreen, LegoU32 p_width, LegoU32 p_height)
{
	SDL_Window* window = AppWindow(p_hWnd);
	if (!window) {
		return;
	}

	MiniwinApp_RunOnMainThread([window, p_fullscreen, p_width, p_height]() {
#ifdef __EMSCRIPTEN__
		// Soft fullscreen only: the canvas already fills the browser tab (sized by CSS, adopted
		// as the window size) and SDL tracks it via SDL_WINDOW_RESIZABLE. Never call
		// SDL_SetWindowFullscreen (the browser Fullscreen API / "real" F11 fullscreen) or
		// SDL_SetWindowSize (which would fight the CSS sizing).
		(void) p_fullscreen;
		(void) p_width;
		(void) p_height;
		SDL_ShowWindow(window);
		SDL_RaiseWindow(window);
#else
		if (p_fullscreen) {
			SDL_SetWindowSize(window, (int) p_width, (int) p_height);
			SDL_SetWindowFullscreen(window, true);
		}
		else {
			SDL_SetWindowFullscreen(window, false);
			SDL_SetWindowSize(window, (int) p_width, (int) p_height);
			SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
		}
		SDL_ShowWindow(window);
		SDL_RaiseWindow(window);
#endif
	});
}

// FUNCTION: LEGORACERS 0x00416b00
LegoS32 Win32GolApp::InitializeDisplay(LegoU32 p_width, LegoU32 p_height, LegoU32 p_bpp, LegoU32 p_flags)
{
	if (m_flags & c_flagDisplayActive) {
		ShutdownDisplay();
	}

	m_width = p_width;
	m_height = p_height;
	m_bpp = p_bpp;
	m_flags = p_flags;

	// A fullscreen toggle during the intro movies happened before this display existed;
	// adopt it so the menu keeps the mode the user chose.
	bool videoFullscreen;
	if (MiniwinApp_ConsumeVideoFullscreenChoice(&videoFullscreen)) {
		if (videoFullscreen) {
			m_flags |= c_flagFullscreen;
		}
		else {
			m_flags &= ~c_flagFullscreen;
		}
	}

#ifdef __EMSCRIPTEN__
	// Browsers can't enter true fullscreen without a user gesture, and we never enter the
	// browser's real fullscreen at all (ToggleFullscreen is a no-op on the web). Boot into
	// (soft) windowed mode; the canvas already fills the tab via CSS, so this stays cleared.
	m_flags &= ~c_flagFullscreen;
#endif

	m_windowStateChanging = TRUE;

	LegoU32 drawFlags = BuildDrawStateFlags(m_flags);
	LegoS32 result = m_golDrawState->RecreateDisplay(p_width, p_height, p_bpp, drawFlags);
	if (result) {
		return result;
	}

	GolCommonDrawState* commonState = static_cast<GolCommonDrawState*>(m_golDrawState);
	Win32GolApp::m_renderer = commonState->m_currentRenderer;
	m_displaySurface = m_golDrawState->m_displaySurface ? 1 : 0;

	// The original forced fullscreen for hardware devices here (m_flags |= c_flagFullscreen);
	// the portable renderers all report as hardware, which would ignore -window. The
	// fullscreen intent already lives in p_flags (set by default, cleared by -window), so
	// honor it directly and let windowed hardware rendering work.
	if (!(m_flags & c_flagFullscreen)) {
		m_windowMode = c_windowModeWindowed;
		ApplyWindowMode(m_hWnd, FALSE, p_width, p_height);
	}
	else {
		m_windowMode = c_windowModeFullscreen;
		GetInputManager()->GetMouse()->SetNonExclusiveMode();
		ApplyWindowMode(m_hWnd, TRUE, p_width, p_height);
	}

	m_windowStateChanging = FALSE;
	m_flags |= c_flagDisplayActive;
	return 0;
}

// FUNCTION: LEGORACERS 0x00416cd0
void Win32GolApp::ToggleFullscreen()
{
#ifdef __EMSCRIPTEN__
	// Soft fullscreen only: the canvas always fills the browser tab and we never enter the
	// browser's real fullscreen, so there is nothing to toggle.
	return;
#endif
	if (m_golDrawState->GetFlags() & GolDrawState::c_flagCreated) {
		OutputDebugString("Toggling full-screen mode\n");

		if (m_flags & c_flagFullscreen) {
			OutputDebugString("--to windowed\n");
			ChangeWindowState(c_windowModeWindowed);
		}
		else {
			OutputDebugString("--to full screen\n");
			ChangeWindowState(c_windowModeFullscreen);
		}
	}
}

// FUNCTION: LEGORACERS 0x00416d20
LegoBool32 Win32GolApp::IsCursorInClientArea(HWND p_hWnd)
{
	RECT rect;
	POINT topLeft;
	POINT bottomRight;
	POINT cursor;

	GetClientRect(p_hWnd, &rect);
	topLeft.x = rect.left;
	topLeft.y = rect.top;
	bottomRight.x = rect.right;
	bottomRight.y = rect.bottom;
	ClientToScreen(p_hWnd, &topLeft);
	ClientToScreen(p_hWnd, &bottomRight);
	GetCursorPos(&cursor);
	return cursor.x >= topLeft.x && cursor.x < bottomRight.x && cursor.y >= topLeft.y && cursor.y < bottomRight.y;
}

// FUNCTION: LEGORACERS 0x00416db0
void Win32GolApp::UpdateMousePosition()
{
	m_eventHandler->OnCursorInside();

	if (m_windowMode == c_windowModeWindowed) {
		RECT rect;
		POINT topLeft;
		POINT bottomRight;
		POINT cursorPos;

		GetClientRect(m_hWnd, &rect);
		topLeft.x = rect.left;
		topLeft.y = rect.top;
		bottomRight.x = rect.right;
		bottomRight.y = rect.bottom;
		ClientToScreen(m_hWnd, &topLeft);
		ClientToScreen(m_hWnd, &bottomRight);
		GetCursorPos(&cursorPos);

		if (cursorPos.x < topLeft.x || cursorPos.x >= bottomRight.x || cursorPos.y < topLeft.y ||
			cursorPos.y >= bottomRight.y) {
			m_eventHandler->OnCursorOutside();
		}
		else {
			LegoFloat width = (LegoFloat) m_golDrawState->m_width;
			LegoFloat height = (LegoFloat) m_golDrawState->m_height;
			// [library:2d] At a wide display mode the menus are the 640x480 canvas,
			// scaled to the window: map the cursor into that space instead.
			{
				int canvasW = m_golDrawState->m_width;
				int canvasH = m_golDrawState->m_height;
				MiniwinGet2DCanvas(canvasW, canvasH, &canvasW, &canvasH);
				width = (LegoFloat) canvasW;
				height = (LegoFloat) canvasH;
			}
			LegoFloat xScale = (((LegoFloat) (bottomRight.x - topLeft.x))) / width;
			LegoFloat yScale = (LegoFloat) (bottomRight.y - topLeft.y) / height;
#ifdef __EMSCRIPTEN__
			// Keep DirectInput's relative mouse deltas in the same UI space as the absolute
			// cursor (window space scaled by xScale/yScale). The web menu cursor follows the
			// absolute position, but menu widgets still read these deltas, so leaving them in
			// raw window space would scale drag input by the fill factor.
			if (MiniwinGetScaleMode() == MINIWIN_SCALE_LETTERBOX) {
				LegoFloat scale = xScale < yScale ? xScale : yScale;
				MiniwinInput_SetMouseScale(1.0f / scale, 1.0f / scale);
			}
			else {
				MiniwinInput_SetMouseScale(1.0f / xScale, 1.0f / yScale);
			}
#endif
			// [library:input] Assert the polled OS cursor only when it actually moved —
			// the original's updates came from mouse-move messages. On touch-only devices
			// (mobile browsers) the SDL mouse never moves, so re-asserting its stale
			// position every tick would zap the cursor to the origin after each finger
			// lift — and drag menu focus off the name-entry field, dismissing the
			// on-screen keyboard. The first poll only primes the comparison.
			static POINT g_lastCursorPos;
			static bool g_lastCursorPosValid = false;
			bool cursorMoved =
				g_lastCursorPosValid && (cursorPos.x != g_lastCursorPos.x || cursorPos.y != g_lastCursorPos.y);
			g_lastCursorPos = cursorPos;
			g_lastCursorPosValid = true;
			if (cursorMoved) {
				cursorPos.x -= topLeft.x;
				cursorPos.y -= topLeft.y;
				// [library:2d] Invert the present letterbox into the 2D canvas (or the
				// whole frame during a race) rather than scaling the window plainly.
				float logicalX;
				float logicalY;
				MiniwinMapWindowToLogical(
					(float) cursorPos.x,
					(float) cursorPos.y,
					(float) (bottomRight.x - topLeft.x),
					(float) (bottomRight.y - topLeft.y),
					m_golDrawState->m_width,
					m_golDrawState->m_height,
					&logicalX,
					&logicalY
				);
				cursorPos.x = static_cast<LONG>(logicalX);
				cursorPos.y = static_cast<LONG>(logicalY);
				m_eventHandler->OnCursorMoved(cursorPos.x, cursorPos.y);
			}
		}
	}
}

// FUNCTION: LEGORACERS 0x00416ef0
LegoS32 Win32GolApp::Tick(GolAppEventHandler* p_eventHandler)
{
	m_eventHandler = p_eventHandler;
	// While a finger owns the menu cursor, the real-mouse re-assert would yank the
	// cursor away between a tap's press and release; the finger position is applied
	// after the drain below instead.
	if (!MiniwinTouch_MenuCursorActive()) {
		UpdateMousePosition();
	}

	// Replaces the PeekMessage pump + AppWndProc: SDL events (forwarded from the main
	// thread, or pumped inline in MiniwinApp_PollEvent on the web) are dispatched to the
	// same GolAppEventHandler notifications the Win32 window procedure produced.
	SDL_Event event;
	do {
		while (MiniwinApp_PollEvent(event)) {
			// Alt+Enter toggles fullscreen and must not leak into the game's input
			// layer (Enter doubles as the menu click).
			if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_RETURN && (event.key.mod & SDL_KMOD_ALT)) {
				ToggleFullscreen();
				g_suppressReturnUp = true;
				continue;
			}
			if (g_suppressReturnUp && event.type == SDL_EVENT_KEY_UP && event.key.key == SDLK_RETURN) {
				g_suppressReturnUp = false;
				continue;
			}

#ifdef __vita__
			// [library:input] Start is the Vita's pause/back key: the original pauses on
			// Escape only, and no gamepad button reaches that path. Rewrite the gamepad
			// event into an Escape key event so both the DirectInput keyboard buffer and
			// the WM_CHAR synthesis below see it. The button is kept out of the joystick's
			// button list (dinput.cpp), so it never doubles as a menu click.
			if ((event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || event.type == SDL_EVENT_GAMEPAD_BUTTON_UP) &&
				event.gbutton.button == SDL_GAMEPAD_BUTTON_START) {
				bool down = event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
				SDL_Event key;
				SDL_zero(key);
				key.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
				key.key.timestamp = event.gbutton.timestamp;
				key.key.scancode = SDL_SCANCODE_ESCAPE;
				key.key.key = SDLK_ESCAPE;
				key.key.down = down;
				event = key;
			}
#endif

			MiniwinInput_HandleEvent(event);
			MiniwinTouch_HandleEvent(event);

			switch (event.type) {
			case SDL_EVENT_QUIT:
				// WM_QUIT equivalent.
				m_eventHandler = 0;
				return 0;
			case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
				NotifyCloseRequested();
				break;
			case SDL_EVENT_KEY_DOWN:
				// WM_CHAR equivalent, synthesized from key events. SDL text input is
				// deliberately not used: staying an Input Method Kit client caused
				// intermittent ~500 ms window-server stalls during races
				// (IMKCFRunLoopWakeUpReliable mach port errors), and the game's text
				// fields only take simple characters.
				if (m_eventHandler) {
					undefined4 ch = 0;
					SDL_Keycode key = event.key.key;
					if (key == SDLK_RETURN) {
						ch = '\r';
					}
					else if (key == SDLK_BACKSPACE) {
						ch = '\b';
					}
					else if (key == SDLK_ESCAPE) {
						ch = 0x1b;
					}
					else if (key >= 32 && key < 127 && !MiniwinTouch_TextInputActive()) {
						// While SDL text input is active (touch on-screen keyboard),
						// printable characters arrive as SDL_EVENT_TEXT_INPUT below;
						// suppressing this synthesis keeps web physical keyboards from
						// double-typing. Return/backspace/escape never ride text input
						// and stay on this path.
						ch = (undefined4) key;
						if (event.key.mod & (SDL_KMOD_SHIFT | SDL_KMOD_CAPS)) {
							if (key >= 'a' && key <= 'z') {
								ch = (undefined4) (key - 'a' + 'A');
							}
							else if (event.key.mod & SDL_KMOD_SHIFT) {
								// US-layout shifted symbols; enough for name entry.
								const char* base = "1234567890-=[]\\;',./`";
								const char* shifted = "!@#$%^&*()_+{}|:\"<>?~";
								const char* hit = strchr(base, (int) key);
								if (hit) {
									ch = (undefined4) shifted[hit - base];
								}
							}
						}
					}
					if (ch) {
						m_eventHandler->OnChar(ch);
						m_eventHandler->VTable0x20(ch);
					}
				}
				break;
			case SDL_EVENT_TEXT_INPUT:
				// Touch on-screen keyboard characters (SDL text input is started only
				// on touch-capable devices — see MiniwinTouch_TextFieldFocus). The
				// game's text fields take simple characters, so ASCII only.
				if (m_eventHandler && MiniwinTouch_TextInputActive() && event.text.text) {
					for (const char* text = event.text.text; *text; text++) {
						unsigned char ch = (unsigned char) *text;
						if (ch >= 32 && ch < 127) {
							m_eventHandler->OnChar((undefined4) ch);
							m_eventHandler->VTable0x20((undefined4) ch);
						}
					}
				}
				break;
			case SDL_EVENT_WINDOW_FOCUS_LOST:
				// WM_ACTIVATEAPP(FALSE) equivalent.
				if ((m_flags & c_flagDisplayActive) && !m_disabled) {
					OutputDebugString("Deactivate App\n");
					OnAppDeactivated();
					if (m_eventHandler) {
						m_eventHandler->OnAppDeactivated();
					}
					m_disabled = TRUE;
					m_pollInput = 0;
					m_inputManager.SuspendActiveDevices();
					MiniwinSound_SetSuspended(true);
				}
				break;
			case SDL_EVENT_WINDOW_FOCUS_GAINED:
				// WM_ACTIVATEAPP(TRUE) / WM_SIZE(SIZE_RESTORED) equivalent.
				if ((m_flags & c_flagDisplayActive) && m_disabled) {
					OutputDebugString("Activate App\n");
					OnAppActivated();
					m_disabled = FALSE;
					m_pollInput = 1;
					m_inputManager.RestoreSuspendedDevices();
					MiniwinSound_SetSuspended(false);
					if (m_eventHandler) {
						m_eventHandler->OnAppActivated();
					}
				}
				break;
			default:
				break;
			}
		}

		// The original minimized and idled while deactivated; sleep here so the whole
		// game (race clock included) pauses until focus returns.
		if (m_disabled) {
			Sleep(50);
		}
	} while (m_disabled);

#ifdef __EMSCRIPTEN__
	// Re-read the cursor after this frame's input is drained so the drawn cursor tracks the
	// current mouse with no one-frame lag; the read at the top of Tick is stale by exactly the
	// events just processed. (Desktop compensates with the DirectInput relative accumulation,
	// which the web disables because the browser provides an absolute cursor.)
	if (!MiniwinTouch_MenuCursorActive()) {
		UpdateMousePosition();
	}
#endif

	// Touch tap-to-click: assert the finger's cursor position after the drain so the
	// click already sitting in the DirectInput ring dispatches under the finger when
	// the menu processes this frame's input.
	if (m_eventHandler && m_golDrawState) {
		long touchCursorX;
		long touchCursorY;
		if (MiniwinTouch_GetMenuCursor(
				&touchCursorX,
				&touchCursorY,
				(int) m_golDrawState->m_width,
				(int) m_golDrawState->m_height
			)) {
			m_eventHandler->OnCursorInside();
			m_eventHandler->OnCursorMoved(touchCursorX, touchCursorY);
		}
	}

	DWORD time = timeGetTime();
	m_frameDeltaMs = time - m_lastFrameTimeMs;
	if (m_frameDeltaMs > m_maxFrameDeltaMs) {
		m_frameDeltaMs = m_maxFrameDeltaMs;
	}
	else if (m_frameDeltaMs < c_minFrameDeltaMs) {
		Sleep(c_minFrameDeltaMs - m_frameDeltaMs);
		time = timeGetTime();
		m_frameDeltaMs = time - m_lastFrameTimeMs;
	}
	m_lastFrameTimeMs = time;

	if (m_pollInput) {
		m_inputManager.PollDevices(m_frameDeltaMs);
	}

	m_eventHandler = 0;
	return 1;
}

// FUNCTION: LEGORACERS 0x00417000
void Win32GolApp::ChangeWindowState(LegoU32 p_mode)
{
	if (m_windowStateChanging) {
		return;
	}
	if (!m_golDrawState) {
		return;
	}
	if (!(m_golDrawState->GetFlags() & GolDrawState::c_flagCreated)) {
		return;
	}
	if (p_mode == m_windowMode) {
		return;
	}

	m_windowStateChanging = TRUE;

	if (m_eventHandler) {
		m_eventHandler->OnWindowModeChanging();
	}

	m_golDrawState->ReleaseDisplay();

	LegoU32 drawFlags = BuildDrawStateFlags(m_flags) & ~GolDrawState::c_flagShowDeviceDialog;

	OutputDebugString("Changing window state\n");

	if (p_mode == c_windowModeWindowed) {
		OutputDebugString("--to windowed\n");
		m_golDrawState->CreateDisplay(
			m_width,
			m_height,
			m_bpp,
			drawFlags & ~(GolDrawState::c_flagHardwareDevice | GolDrawState::c_flagBit10)
		);

		// The original stays full screen here when the device can only be created as a
		// hardware (full-screen) device; the portable backends always render to a window,
		// so honor the windowed request directly.
		m_flags &= ~c_flagFullscreen;
		m_windowMode = c_windowModeWindowed;
		ApplyWindowMode(m_hWnd, FALSE, m_width, m_height);

		if (m_eventHandler) {
			m_eventHandler->OnWindowModeChanged();
		}
	}
	else if (p_mode == c_windowModeFullscreen) {
		OutputDebugString("--to full screen\n");
		m_flags |= c_flagFullscreen;
		LegoU32 fullscreenFlags = drawFlags | (GolDrawState::c_flagHardwareDevice | GolDrawState::c_flagBit10);
		m_windowMode = c_windowModeFullscreen;
		GetInputManager()->GetMouse()->SetNonExclusiveMode();
		ApplyWindowMode(m_hWnd, TRUE, m_width, m_height);

		m_golDrawState->CreateDisplay(m_width, m_height, m_bpp, fullscreenFlags);

		if (m_eventHandler) {
			m_eventHandler->OnWindowModeChanged();
		}
	}
	else if (p_mode == c_windowModeMinimized) {
		OutputDebugString("--to minimized\n");
		SDL_Window* window = AppWindow(m_hWnd);
		MiniwinApp_RunOnMainThread([window]() { SDL_MinimizeWindow(window); });
		m_windowMode = c_windowModeMinimized;
	}

	m_windowStateChanging = FALSE;
}

// FUNCTION: LEGORACERS 0x00417900
LegoU32 Win32GolApp::BuildDrawStateFlags(LegoU32 p_flags)
{
	LegoU32 result = 0;
	if (p_flags & c_flagFullscreen) {
		result |= GolDrawState::c_flagHardwareDevice | GolDrawState::c_flagBit10;
	}
	if (p_flags & c_flagBit5) {
		result |= GolDrawState::c_flagBit11;
	}
	if (p_flags & c_flagZBuffer) {
		result |= GolDrawState::c_flagZBuffer;
	}
	if (p_flags & c_flagAntialias) {
		result |= GolDrawState::c_flagAntialias;
	}
	if (p_flags & c_flagPrimaryDriver) {
		result |= GolDrawState::c_flagBit13;
	}
	if (p_flags & c_flagSelect3DDevice) {
		result |= GolDrawState::c_flagShowDeviceDialog;
	}
	if (p_flags & c_flagForceSoftware) {
		result |= GolDrawState::c_flagForceSoftware;
	}
	if (p_flags & c_flagBit17) {
		result |= GolDrawState::c_flagBit17;
	}
	if (p_flags & c_flagDeviceSelected) {
		result |= GolDrawState::c_flagDeviceSelected;
	}
	if (p_flags & c_flagTexturePalettes) {
		result |= GolDrawState::c_flagTexturePalettes;
	}
	if (p_flags & c_flagSystemMemorySurfaces) {
		result |= GolDrawState::c_flagSystemMemorySurfaces;
	}
	if (p_flags & c_flagAlphaTransparency) {
		result |= GolDrawState::c_flagPreferAlphaTest;
	}

	return result;
}

// FUNCTION: LEGORACERS 0x00417980
InputManager* Win32GolApp::GetInputManager()
{
	return &m_inputManager;
}
