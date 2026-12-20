// [library:window] Thread-safe SDL event queue between the main thread and the game
// thread.

#include "miniwin.h"

#include <miniwin/miniwinapp.h>
#include <vector>

// SDL frees dynamically allocated event payloads (text input strings) once the
// original event goes out of scope on the main thread, so the queue keeps its own
// copy of the text and repoints the event at it when handing it out.
struct QueuedEvent {
	SDL_Event m_event;
	char m_text[64];
};

static SDL_Mutex* g_queueMutex;
static std::vector<QueuedEvent> g_queue;
static size_t g_queueHead;

static MiniwinScaleMode g_scaleMode = MINIWIN_SCALE_LETTERBOX;

void MiniwinSetScaleMode(MiniwinScaleMode p_mode)
{
	g_scaleMode = p_mode;
}

MiniwinScaleMode MiniwinGetScaleMode()
{
	return g_scaleMode;
}

static const int MINIWIN_2D_CANVAS_WIDTH = 640;
static const int MINIWIN_2D_CANVAS_HEIGHT = 480;
// The canvas switch lives in SDL's global properties, not in a static here: on desktop
// miniwin is linked into both LEGORacers and GolDP (a separate shared library), so a
// static would give the game's toggles and the backend that presents the frame two
// different copies. SDL3 is one shared module, so its properties are seen by both.
static const char* const c_canvasDisabledProperty = "miniwin.2d_canvas.disabled";
static const char* const c_canvasWidthProperty = "miniwin.2d_canvas.width";
static const char* const c_canvasHeightProperty = "miniwin.2d_canvas.height";

static bool CanvasEnabled()
{
	return !SDL_GetBooleanProperty(SDL_GetGlobalProperties(), c_canvasDisabledProperty, false);
}

void MiniwinSet2DCanvas(bool p_enabled)
{
	SDL_PropertiesID props = SDL_GetGlobalProperties();
	SDL_SetBooleanProperty(props, c_canvasDisabledProperty, !p_enabled);
	SDL_ClearProperty(props, c_canvasWidthProperty);
	SDL_ClearProperty(props, c_canvasHeightProperty);
}

void MiniwinSet2DCanvasSize(int p_width, int p_height)
{
	SDL_PropertiesID props = SDL_GetGlobalProperties();
	SDL_SetNumberProperty(props, c_canvasWidthProperty, p_width);
	SDL_SetNumberProperty(props, c_canvasHeightProperty, p_height);
}

bool MiniwinGet2DCanvas(int p_logicalW, int p_logicalH, int* p_w, int* p_h)
{
	int w = p_logicalW;
	int h = p_logicalH;
	if (CanvasEnabled() && MiniwinBackend_Presents2DCanvas()) {
		SDL_PropertiesID props = SDL_GetGlobalProperties();
		int canvasW = (int) SDL_GetNumberProperty(props, c_canvasWidthProperty, MINIWIN_2D_CANVAS_WIDTH);
		int canvasH = (int) SDL_GetNumberProperty(props, c_canvasHeightProperty, MINIWIN_2D_CANVAS_HEIGHT);
		if (canvasW > 0 && w > canvasW) {
			w = canvasW;
		}
		if (canvasH > 0 && h > canvasH) {
			h = canvasH;
		}
	}
	if (p_w) {
		*p_w = w;
	}
	if (p_h) {
		*p_h = h;
	}
	return w < p_logicalW || h < p_logicalH;
}

void MiniwinMapWindowToLogical(
	float p_wx,
	float p_wy,
	float p_windowW,
	float p_windowH,
	int p_logicalW,
	int p_logicalH,
	float* p_x,
	float* p_y
)
{
	int canvasW = p_logicalW;
	int canvasH = p_logicalH;
	MiniwinGet2DCanvas(p_logicalW, p_logicalH, &canvasW, &canvasH);

	// Recompute the backend's letterbox in window space rather than asking the backend:
	// on desktop the backend lives in GolDP's copy of miniwin, not this one. The window
	// and drawable differ only by a uniform DPI scale, so the ratios are the same.
	float x = 0.0f;
	float y = 0.0f;
	if (p_windowW > 0.0f && p_windowH > 0.0f && canvasW > 0 && canvasH > 0) {
		float vpW = p_windowW;
		float vpH = p_windowH;
		if (MiniwinGetScaleMode() == MINIWIN_SCALE_LETTERBOX) {
			vpH = p_windowW * (float) canvasH / (float) canvasW;
			if (vpH > p_windowH) {
				vpH = p_windowH;
				vpW = p_windowH * (float) canvasW / (float) canvasH;
			}
		}
		float vpX = (p_windowW - vpW) * 0.5f;
		float vpY = (p_windowH - vpH) * 0.5f;
		x = (p_wx - vpX) * (float) canvasW / vpW;
		y = (p_wy - vpY) * (float) canvasH / vpH;
	}

	if (x < 0.0f) {
		x = 0.0f;
	}
	else if (x > (float) (canvasW - 1)) {
		x = (float) (canvasW - 1);
	}
	if (y < 0.0f) {
		y = 0.0f;
	}
	else if (y > (float) (canvasH - 1)) {
		y = (float) (canvasH - 1);
	}
	*p_x = x;
	*p_y = y;
}

static MiniwinRenderResolution g_renderResolution = MINIWIN_RESOLUTION_NATIVE;

void MiniwinSetRenderResolution(MiniwinRenderResolution p_resolution)
{
	g_renderResolution = p_resolution;
}

MiniwinRenderResolution MiniwinGetRenderResolution()
{
	return g_renderResolution;
}

// The video player toggles fullscreen directly on the window (the game's display does not
// exist yet during the movies), so this one-shot carries the choice into the game's first
// display init — otherwise the main menu snaps back to the launch mode. 0 = no choice
// (the zero-initialized default), 1 = windowed, 2 = fullscreen.
static SDL_AtomicInt g_videoFullscreenChoice;

void MiniwinApp_SetVideoFullscreenChoice(bool p_fullscreen)
{
	SDL_SetAtomicInt(&g_videoFullscreenChoice, p_fullscreen ? 2 : 1);
}

bool MiniwinApp_ConsumeVideoFullscreenChoice(bool* p_fullscreen)
{
	int value = SDL_SetAtomicInt(&g_videoFullscreenChoice, 0);
	if (value == 0) {
		return false;
	}
	*p_fullscreen = value == 2;
	return true;
}

SDL_AtomicInt g_miniwinHeartbeat;
SDL_AtomicInt g_miniwinPhase;

// RACERS_WATCHDOG=<ms>: report game-thread stalls longer than the threshold along
// with the miniwin phase the thread is stuck in.
static int SDLCALL WatchdogThread(void* p_threshold)
{
	Uint64 thresholdMs = (Uint64) (uintptr_t) p_threshold;
	int lastBeat = -1;
	Uint64 lastChangeMs = SDL_GetTicks();
	bool reported = false;

	for (;;) {
		SDL_Delay(25);

		int beat = SDL_GetAtomicInt(&g_miniwinHeartbeat);
		Uint64 nowMs = SDL_GetTicks();
		if (beat != lastBeat) {
			if (reported) {
				SDL_Log("[watchdog] game thread resumed after %llu ms", (unsigned long long) (nowMs - lastChangeMs));
			}
			lastBeat = beat;
			lastChangeMs = nowMs;
			reported = false;
		}
		else if (!reported && nowMs - lastChangeMs > thresholdMs) {
			reported = true;
			SDL_Log(
				"[watchdog] game thread stalled %llu ms (phase %d) at t=%llu",
				(unsigned long long) (nowMs - lastChangeMs),
				SDL_GetAtomicInt(&g_miniwinPhase),
				(unsigned long long) nowMs
			);
		}
	}

	return 0;
}

static void EnsureWatchdog()
{
	static bool started;
	if (started) {
		return;
	}
	started = true;

	const char* spec = getenv("RACERS_WATCHDOG");
	if (spec && spec[0]) {
		int thresholdMs = SDL_atoi(spec);
		if (thresholdMs <= 0) {
			thresholdMs = 250;
		}
		SDL_DetachThread(SDL_CreateThread(WatchdogThread, "MiniwinWatchdog", (void*) (uintptr_t) thresholdMs));
	}
}

static void EnsureQueue()
{
	if (!g_queueMutex) {
		g_queueMutex = SDL_CreateMutex();
	}
}

void MiniwinApp_PushEvent(const SDL_Event& p_event)
{
	EnsureQueue();
	SDL_LockMutex(g_queueMutex);

	QueuedEvent entry;
	entry.m_event = p_event;
	entry.m_text[0] = '\0';
	if (p_event.type == SDL_EVENT_TEXT_INPUT && p_event.text.text) {
		SDL_strlcpy(entry.m_text, p_event.text.text, sizeof(entry.m_text));
	}
	g_queue.push_back(entry);

	SDL_UnlockMutex(g_queueMutex);
}

bool MiniwinApp_PollEvent(SDL_Event& p_event)
{
	EnsureWatchdog();
	SDL_AddAtomicInt(&g_miniwinHeartbeat, 1);

#ifdef __EMSCRIPTEN__
	// On the web the blocking game loop runs on the main thread, so no SDL_AppEvent callback
	// fires. Pump SDL events into the queue here (before locking; MiniwinApp_PushEvent takes
	// the same mutex) so every loop that drains this queue — intro videos, menus, races —
	// receives input. SDL_PollEvent runs on the main thread, which is where the game lives.
	{
		SDL_Event sdlEvent;
		while (SDL_PollEvent(&sdlEvent)) {
			MiniwinApp_PushEvent(sdlEvent);
		}
	}
#endif

	EnsureQueue();
	SDL_LockMutex(g_queueMutex);

	bool result = false;
	if (g_queueHead < g_queue.size()) {
		static char textBuffer[64];
		QueuedEvent& entry = g_queue[g_queueHead];
		p_event = entry.m_event;
		if (p_event.type == SDL_EVENT_TEXT_INPUT) {
			SDL_strlcpy(textBuffer, entry.m_text, sizeof(textBuffer));
			p_event.text.text = textBuffer;
		}
		g_queueHead++;
		result = true;
	}
	else if (!g_queue.empty()) {
		g_queue.clear();
		g_queueHead = 0;
	}

	SDL_UnlockMutex(g_queueMutex);
	return result;
}
