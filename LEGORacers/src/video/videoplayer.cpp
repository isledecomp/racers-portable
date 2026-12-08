// [library:video] The DirectShow-based player is replaced by an in-tree pipeline:
// AviReader demuxes the RIFF container and the vendored FFmpeg Indeo 5 decoder produces
// YUV410P pictures (validated byte-exact against ffmpeg). Each frame is converted to
// RGBA and presented through the active miniwin render backend (SDL_GPU / OpenGL 3.3),
// so the intro/cutscene movies use the same renderer as the rest of the game.

#include "video/videoplayer.h"

#include "app/main.h"
#include "compat.h"
#include "decomp.h"
#include "video/avireader.h"

#include <SDL3/SDL.h>
#ifdef __vita__
#include <malloc.h>
#endif
#include <indeo5dec.h>
#include <miniwin/miniwinapp.h>
#include <miniwin/touch.h>
#include <stdlib.h>
#include <string.h>

namespace
{

struct VideoContext {
	SDL_Window* m_window = nullptr;
};

VideoContext* g_video;

// BT.601 limited-range YUV410P to RGBA with nearest-neighbour chroma. The chroma terms
// are shared by each 4x4 block, so they are computed once per four pixels of a row.
inline static uint8_t ClampByte(int p_value)
{
	return (uint8_t) (p_value < 0 ? 0 : (p_value > 255 ? 255 : p_value));
}

void ConvertFrameToRgba(const Indeo5Frame& p_frame, uint8_t* p_rgba)
{
	int width = p_frame.width;
	for (int y = 0; y < p_frame.height; y++) {
		const uint8_t* lumaRow = p_frame.data[0] + (size_t) y * p_frame.linesize[0];
		const uint8_t* chromaURow = p_frame.data[1] + (size_t) (y / 4) * p_frame.linesize[1];
		const uint8_t* chromaVRow = p_frame.data[2] + (size_t) (y / 4) * p_frame.linesize[2];
		uint8_t* out = p_rgba + (size_t) y * width * 4;

		for (int x = 0; x < width; x += 4) {
			int chromaU = chromaURow[x / 4] - 128;
			int chromaV = chromaVRow[x / 4] - 128;
			int redTerm = 409 * chromaV + 128;
			int greenTerm = -100 * chromaU - 208 * chromaV + 128;
			int blueTerm = 516 * chromaU + 128;
			int run = width - x < 4 ? width - x : 4;
			for (int i = 0; i < run; i++) {
				int luma = (lumaRow[x + i] - 16) * 298;
				out[0] = ClampByte((luma + redTerm) >> 8);
				out[1] = ClampByte((luma + greenTerm) >> 8);
				out[2] = ClampByte((luma + blueTerm) >> 8);
				out[3] = 0xFF;
				out += 4;
			}
		}
	}
}

uint32_t Fourcc(const char* p_tag)
{
	return (uint32_t) ((uint8_t) p_tag[0] | ((uint8_t) p_tag[1] << 8) | ((uint8_t) p_tag[2] << 16) |
					   ((uint8_t) p_tag[3] << 24));
}

bool OpenIndeo5Avi(AviReader& p_reader, const char* p_filename)
{
	return p_reader.Open(p_filename) && p_reader.GetVideoCodec() == Fourcc("IV50");
}

// Modifier keys (Alt/Ctrl/Shift/GUI) should not skip a movie on their own — Alt is the
// first half of the Alt+Enter fullscreen chord.
bool IsModifierKey(SDL_Keycode p_key)
{
	switch (p_key) {
	case SDLK_LALT:
	case SDLK_RALT:
	case SDLK_LCTRL:
	case SDLK_RCTRL:
	case SDLK_LSHIFT:
	case SDLK_RSHIFT:
	case SDLK_LGUI:
	case SDLK_RGUI:
		return true;
	default:
		return false;
	}
}

} // namespace

extern LegoS32 g_argc;
extern LegoChar* g_argv[32];

// The movies run before the game decides its display mode; mirror the intent the game
// will apply afterwards (fullscreen unless -window was given) so fullscreen launches do
// not play the intros in a window first.
static bool WantsFullscreen()
{
	for (LegoS32 i = 0; i < g_argc; i++) {
		if (g_argv[i] && strcmp(g_argv[i], "-window") == 0) {
			return false;
		}
	}
	return true;
}

int VideoPlayer::Begin(Win32GolApp* p_golApp, DWORD p_width, DWORD p_height)
{
	SDL_Window* window = reinterpret_cast<SDL_Window*>(p_golApp->GetHwnd());
	if (!window || g_video) {
		return 0;
	}

	bool fullscreen = WantsFullscreen();
	MiniwinApp_RunOnMainThread([window, p_width, p_height, fullscreen]() {
#ifdef __EMSCRIPTEN__
		// Soft fullscreen only: the canvas fills the browser tab via CSS. Never enter the
		// browser's real fullscreen or resize the canvas.
		(void) p_width;
		(void) p_height;
		(void) fullscreen;
#else
		if (fullscreen) {
			SDL_SetWindowFullscreen(window, true);
		}
		else {
			SDL_SetWindowSize(window, (int) p_width, (int) p_height);
			SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
		}
#endif
		SDL_ShowWindow(window);
	});

	VideoContext* video = new VideoContext;
	video->m_window = window;
	g_video = video;
	return 1;
}

int VideoPlayer::End(Win32GolApp*)
{
	if (!g_video) {
		return 1;
	}

	delete g_video;
	g_video = nullptr;
	return 1;
}

namespace
{

// Decoded frames travel from the decode thread to the presenting game thread through a
// small ring of YUV buffers: the decode thread owns a slot from "free" to "ready", the
// game thread from "ready" back to "free". The colour conversion happens on the game
// thread, which has nothing else to do during a movie, so the decoder gets the whole
// frame period to itself (a busy Indeo frame takes most of it on the Vita).
const int c_frameSlotCount = 3;

struct FrameSlot {
	uint8_t* m_planes[3] = {nullptr, nullptr, nullptr}; // Y, U, V (4:1:0), tightly packed
	int m_linesize[3] = {0, 0, 0};
	int m_width = 0;
	int m_height = 0;
	Uint64 m_index = 0; // frame number in the stream, for pacing
};

bool AllocFrameSlot(FrameSlot& p_slot, int p_width, int p_height)
{
	int chromaWidth = (p_width + 3) / 4;
	int chromaHeight = (p_height + 3) / 4;
	p_slot.m_linesize[0] = p_width;
	p_slot.m_linesize[1] = p_slot.m_linesize[2] = chromaWidth;
	p_slot.m_planes[0] = (uint8_t*) malloc((size_t) p_width * p_height);
	p_slot.m_planes[1] = (uint8_t*) malloc((size_t) chromaWidth * chromaHeight);
	p_slot.m_planes[2] = (uint8_t*) malloc((size_t) chromaWidth * chromaHeight);
	return p_slot.m_planes[0] && p_slot.m_planes[1] && p_slot.m_planes[2];
}

void FreeFrameSlot(FrameSlot& p_slot)
{
	for (int i = 0; i < 3; i++) {
		free(p_slot.m_planes[i]);
		p_slot.m_planes[i] = nullptr;
	}
}

// Copies the decoder's planes (valid only until the next decode) into the slot.
void CopyFrameToSlot(const Indeo5Frame& p_frame, FrameSlot& p_slot, int p_maxWidth, int p_maxHeight)
{
	int width = p_frame.width < p_maxWidth ? p_frame.width : p_maxWidth;
	int height = p_frame.height < p_maxHeight ? p_frame.height : p_maxHeight;
	int chromaWidth = (width + 3) / 4;
	int chromaHeight = (height + 3) / 4;
	for (int y = 0; y < height; y++) {
		memcpy(
			p_slot.m_planes[0] + (size_t) y * p_slot.m_linesize[0],
			p_frame.data[0] + (size_t) y * p_frame.linesize[0],
			width
		);
	}
	for (int plane = 1; plane < 3; plane++) {
		for (int y = 0; y < chromaHeight; y++) {
			memcpy(
				p_slot.m_planes[plane] + (size_t) y * p_slot.m_linesize[plane],
				p_frame.data[plane] + (size_t) y * p_frame.linesize[plane],
				chromaWidth
			);
		}
	}
	p_slot.m_width = width;
	p_slot.m_height = height;
}

// Video chunks travel from the reader thread to the decode thread through a byte-bounded
// queue. The reader runs well ahead of the decoder (reading a chunk from the card costs
// milliseconds, decoding it most of the frame period on the Vita), and it hands audio
// chunks to the SDL stream as it meets them, so the sound is buffered seconds ahead of
// the picture and never starves on a decoder that is merely keeping up.
struct Packet {
	uint8_t* m_data = nullptr;
	size_t m_size = 0; // 0: dropped-frame placeholder, still advances the frame index
	Packet* m_next = nullptr;
};

const size_t c_packetQueueMaxBytes = 6 * 1024 * 1024; // ~10 s of a 15 fps Indeo stream

struct PacketQueue {
	SDL_Mutex* m_mutex = nullptr;
	SDL_Condition* m_cond = nullptr;
	Packet* m_head = nullptr;
	Packet* m_tail = nullptr;
	size_t m_bytes = 0;
	bool m_eof = false;
};

struct DecodeJob {
	AviReader* m_reader = nullptr;
	Indeo5Decoder* m_decoder = nullptr;
	SDL_AudioStream* m_audio = nullptr;
	PacketQueue m_queue;
	FrameSlot m_slots[c_frameSlotCount];
	SDL_Semaphore* m_freeSlots = nullptr;
	SDL_Semaphore* m_readySlots = nullptr;
	SDL_AtomicInt m_stop;
	SDL_AtomicInt m_done;
	int m_maxWidth = 0;
	int m_maxHeight = 0;
	// Stats (RACERS_GL_STATS), written by the decode thread, read after it has finished
	// a batch (racy by design: numbers for a log line, not for control flow).
	Uint64 m_decodeNs = 0;
};

// Demux on a thread of its own (see PacketQueue).
int ReaderThread(void* p_userdata)
{
	DecodeJob* job = (DecodeJob*) p_userdata;
	PacketQueue& queue = job->m_queue;

	const uint8_t* data;
	size_t size;
	AviReader::ChunkType type;
	while (!SDL_GetAtomicInt(&job->m_stop) &&
		   (type = job->m_reader->ReadChunk(&data, &size)) != AviReader::e_endOfFile) {
		if (type == AviReader::e_audio) {
			if (job->m_audio && size) {
				SDL_PutAudioStreamData(job->m_audio, data, (int) size);
			}
			continue;
		}

		Packet* packet = (Packet*) calloc(1, sizeof(Packet));
		if (!packet) {
			break;
		}
		if (size) {
			packet->m_data = (uint8_t*) malloc(size);
			if (!packet->m_data) {
				free(packet);
				break;
			}
			memcpy(packet->m_data, data, size);
			packet->m_size = size;
		}

		SDL_LockMutex(queue.m_mutex);
		while (queue.m_bytes >= c_packetQueueMaxBytes && !SDL_GetAtomicInt(&job->m_stop)) {
			SDL_WaitConditionTimeout(queue.m_cond, queue.m_mutex, 50);
		}
		if (queue.m_tail) {
			queue.m_tail->m_next = packet;
		}
		else {
			queue.m_head = packet;
		}
		queue.m_tail = packet;
		queue.m_bytes += size;
		SDL_BroadcastCondition(queue.m_cond);
		SDL_UnlockMutex(queue.m_mutex);
	}

	SDL_LockMutex(queue.m_mutex);
	queue.m_eof = true;
	SDL_BroadcastCondition(queue.m_cond);
	SDL_UnlockMutex(queue.m_mutex);
	return 0;
}

// Pops the next video packet; null at end of stream or on stop.
Packet* PopPacket(DecodeJob* p_job)
{
	PacketQueue& queue = p_job->m_queue;
	SDL_LockMutex(queue.m_mutex);
	while (!queue.m_head && !queue.m_eof && !SDL_GetAtomicInt(&p_job->m_stop)) {
		SDL_WaitConditionTimeout(queue.m_cond, queue.m_mutex, 50);
	}
	Packet* packet = queue.m_head;
	if (packet) {
		queue.m_head = packet->m_next;
		if (!queue.m_head) {
			queue.m_tail = nullptr;
		}
		queue.m_bytes -= packet->m_size;
		SDL_BroadcastCondition(queue.m_cond);
	}
	SDL_UnlockMutex(queue.m_mutex);
	return packet;
}

void FreePacket(Packet* p_packet)
{
	if (p_packet) {
		free(p_packet->m_data);
		free(p_packet);
	}
}

// Decode on a thread of its own: on the Vita the decode of a busy Indeo frame alone
// takes most of the 15 fps budget on one core.
int DecodeThread(void* p_userdata)
{
	DecodeJob* job = (DecodeJob*) p_userdata;
	int writeIndex = 0;
	Uint64 frameIndex = 0;
	const bool stats = SDL_getenv("RACERS_GL_STATS") != NULL;

	Packet* packet;
	while (!SDL_GetAtomicInt(&job->m_stop) && (packet = PopPacket(job)) != nullptr) {
		if (packet->m_size == 0) {
			FreePacket(packet);
			frameIndex++; // dropped-frame placeholder still advances time
			continue;
		}

		Indeo5Frame frame;
		Uint64 t0 = stats ? SDL_GetTicksNS() : 0;
		int decoded = Indeo5_Decode(job->m_decoder, packet->m_data, packet->m_size, &frame);
		FreePacket(packet);
		if (decoded != 1) {
			frameIndex++;
			continue;
		}
		Uint64 t1 = stats ? SDL_GetTicksNS() : 0;

		// Wait for a free slot, checking the stop flag so an abort never blocks here.
		while (!SDL_GetAtomicInt(&job->m_stop) && !SDL_WaitSemaphoreTimeout(job->m_freeSlots, 50)) {
		}
		if (SDL_GetAtomicInt(&job->m_stop)) {
			break;
		}

		FrameSlot& slot = job->m_slots[writeIndex];
		writeIndex = (writeIndex + 1) % c_frameSlotCount;
		CopyFrameToSlot(frame, slot, job->m_maxWidth, job->m_maxHeight);
		slot.m_index = frameIndex++;
		if (stats) {
			job->m_decodeNs += t1 - t0;
		}
		SDL_SignalSemaphore(job->m_readySlots);
	}

	SDL_SetAtomicInt(&job->m_done, 1);
	return 0;
}

} // namespace

int VideoPlayer::Play(Win32GolApp* p_golApp, LPCSTR p_filename, int p_abortableOnKey, int p_autoRewind)
{
	(void) p_autoRewind; // the game never passes TRUE

#ifdef __vita__
	// The game plays the LEGO logo (lmicmp.avi, 20 s) with p_abortableOnKey FALSE and
	// the two intros with TRUE. On the Vita a key, click, gamepad button or tap skips
	// every movie: on a handheld an unskippable logo on each launch is a cost the
	// original's CD drive never had to justify. Desktop and web keep the original's
	// behaviour. RACERS_SKIP_MOVIES still drops named movies outright.
	p_abortableOnKey = TRUE;
#endif

	if (!g_video || !p_filename) {
		return 1;
	}

	// RACERS_SKIP_MOVIES="lmicmp.avi,hvscmp.avi": skip the named movies outright, without
	// a frame shown. -novideo skips all.
	if (const char* skipList = SDL_getenv("RACERS_SKIP_MOVIES")) {
		size_t nameLen = strlen(p_filename);
		for (const char* p = skipList; *p;) {
			const char* end = strchr(p, ',');
			size_t len = end ? (size_t) (end - p) : strlen(p);
			if (len == nameLen && SDL_strncasecmp(p, p_filename, len) == 0) {
				SDL_Log("VideoPlayer: '%s' skipped (RACERS_SKIP_MOVIES)", p_filename);
				return 1;
			}
			p = end ? end + 1 : p + len;
		}
	}

	AviReader reader;
	if (!OpenIndeo5Avi(reader, p_filename)) {
		SDL_Log("VideoPlayer: no Indeo 5 stream for '%s', skipping", p_filename);
		return 1;
	}

	int width = (int) reader.GetWidth();
	int height = (int) reader.GetHeight();
	Indeo5Decoder* decoder = Indeo5_Open(width, height);
	if (!decoder) {
		return 1;
	}

	SDL_AudioStream* audio = NULL;
	if (reader.HasAudio() && reader.GetAudioBitsPerSample() == 16) {
		SDL_AudioSpec spec;
		spec.format = SDL_AUDIO_S16LE;
		spec.channels = (int) reader.GetAudioChannels();
		spec.freq = (int) reader.GetAudioSampleRate();
		audio = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
		if (audio) {
			SDL_ResumeAudioStreamDevice(audio);
		}
	}

	DecodeJob job;
	job.m_reader = &reader;
	job.m_decoder = decoder;
	job.m_audio = audio;
	job.m_maxWidth = width;
	job.m_maxHeight = height;
	SDL_SetAtomicInt(&job.m_stop, 0);
	SDL_SetAtomicInt(&job.m_done, 0);
	uint8_t* rgba = (uint8_t*) malloc((size_t) width * height * 4);
	bool slotsOk = rgba != nullptr;
	for (int i = 0; i < c_frameSlotCount; i++) {
		slotsOk = AllocFrameSlot(job.m_slots[i], width, height) && slotsOk;
	}
	job.m_freeSlots = SDL_CreateSemaphore(c_frameSlotCount);
	job.m_readySlots = SDL_CreateSemaphore(0);

	job.m_queue.m_mutex = SDL_CreateMutex();
	job.m_queue.m_cond = SDL_CreateCondition();

	// The Vita's default SDL thread stack is 64 KiB; the decoder wants more.
	auto startThread = [&](SDL_ThreadFunction p_entry, const char* p_name, Sint64 p_stack) -> SDL_Thread* {
		SDL_PropertiesID props = SDL_CreateProperties();
		SDL_SetPointerProperty(props, SDL_PROP_THREAD_CREATE_ENTRY_FUNCTION_POINTER, (void*) p_entry);
		SDL_SetStringProperty(props, SDL_PROP_THREAD_CREATE_NAME_STRING, p_name);
		SDL_SetPointerProperty(props, SDL_PROP_THREAD_CREATE_USERDATA_POINTER, &job);
		SDL_SetNumberProperty(props, SDL_PROP_THREAD_CREATE_STACKSIZE_NUMBER, p_stack);
		SDL_Thread* created = SDL_CreateThreadWithProperties(props);
		SDL_DestroyProperties(props);
		return created;
	};
	SDL_Thread* thread = nullptr;
	SDL_Thread* readerThread = nullptr;
	if (slotsOk && job.m_freeSlots && job.m_readySlots && job.m_queue.m_mutex && job.m_queue.m_cond) {
		thread = startThread(DecodeThread, "VideoDecode", 1024 * 1024);
		if (thread) {
			readerThread = startThread(ReaderThread, "VideoRead", 256 * 1024);
		}
	}

	Uint64 startNs = 0;
	Uint64 frameDurationNs = reader.GetFrameDurationUs() * 1000ull;
	bool aborted = false;

	// RACERS_GL_STATS=1: per-stage cost every 30 presented frames (decode on the decode
	// thread, wait / convert / present here).
	static const bool stats = SDL_getenv("RACERS_GL_STATS") != NULL;
	Uint64 statPresentNs = 0, statWaitNs = 0, statConvertNs = 0;
	Uint32 statFrames = 0;

	// Drain forwarded events: abort on a key or click when allowed. A quit ends
	// playback and is re-queued for the game loop AFTER the drain — re-pushing
	// mid-drain would make this loop consume its own event forever.
	auto drainEvents = [&]() {
		SDL_Event event;
		SDL_Event repostEvent;
		bool repost = false;
		while (MiniwinApp_PollEvent(event)) {
			if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
				repostEvent = event;
				repost = true;
				aborted = true;
			}
			else if (
				event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_RETURN && (event.key.mod & SDL_KMOD_ALT)
			) {
#ifndef __EMSCRIPTEN__
				// Alt+Enter toggles fullscreen, mirroring the game's message pump. The
				// game's own toggle is unavailable here (its display does not exist until
				// the movies finish), so drive the window directly and hand the resulting
				// mode to the game's first display init; the backend reads the drawable
				// size every present, so the letterbox follows. On the web we stay in soft
				// fullscreen (fill the tab) and never enter the browser's real fullscreen.
				SDL_Window* window = g_video->m_window;
				MiniwinApp_RunOnMainThread([window]() {
					bool fullscreen = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
					SDL_SetWindowFullscreen(window, !fullscreen);
					MiniwinApp_SetVideoFullscreenChoice(!fullscreen);
				});
#endif
			}
			else if (
				p_abortableOnKey &&
				((event.type == SDL_EVENT_KEY_DOWN && !IsModifierKey(event.key.key)) ||
				 event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
				 // Touch: SDL's touch->mouse synthesis is disabled, so taps skip movies
				 // via their finger events (direct touchscreens only — a trackpad rest
				 // must not skip).
				 (event.type == SDL_EVENT_FINGER_DOWN &&
				  (SDL_GetTouchDeviceType(event.tfinger.touchID) == SDL_TOUCH_DEVICE_DIRECT ||
				   event.tfinger.touchID == MINIWIN_TOUCH_TEST_DEVICE)))
			) {
				aborted = true;
			}
		}
		if (repost) {
			MiniwinApp_PushEvent(repostEvent);
		}
	};

	int readIndex = 0;
	while (thread && !aborted) {
		// Wait for the next decoded frame, draining events meanwhile so a skip during a
		// slow stretch is not delayed by the decoder.
		Uint64 t0 = stats ? SDL_GetTicksNS() : 0;
		bool got = false;
		while (!aborted) {
			if (SDL_WaitSemaphoreTimeout(job.m_readySlots, 20)) {
				got = true;
				break;
			}
			if (SDL_GetAtomicInt(&job.m_done) && !SDL_TryWaitSemaphore(job.m_readySlots)) {
				break;
			}
			else if (SDL_GetAtomicInt(&job.m_done)) {
				got = true; // a frame arrived between the two checks
				break;
			}
			drainEvents();
		}
		if (!got) {
			break;
		}

		FrameSlot& slot = job.m_slots[readIndex];
		readIndex = (readIndex + 1) % c_frameSlotCount;

		// Pace against the wall clock from the first presented frame.
		if (!startNs) {
			startNs = SDL_GetTicksNS();
		}
		Uint64 targetNs = startNs + slot.m_index * frameDurationNs;
		Uint64 nowNs = SDL_GetTicksNS();
		if (targetNs > nowNs) {
			SDL_DelayPrecise(targetNs - nowNs);
		}

		Uint64 t1 = stats ? SDL_GetTicksNS() : 0;
		Indeo5Frame frame;
		for (int i = 0; i < 3; i++) {
			frame.data[i] = slot.m_planes[i];
			frame.linesize[i] = slot.m_linesize[i];
		}
		frame.width = slot.m_width;
		frame.height = slot.m_height;
		ConvertFrameToRgba(frame, rgba);
		SDL_SignalSemaphore(job.m_freeSlots); // the slot is free as soon as it is converted
		Uint64 t2 = stats ? SDL_GetTicksNS() : 0;
		MiniwinBackend_PresentVideoFrame(g_video->m_window, rgba, frame.width, frame.height);
		if (stats) {
			Uint64 t3 = SDL_GetTicksNS();
			statWaitNs += t1 - t0;
			statConvertNs += t2 - t1;
			statPresentNs += t3 - t2;
			if (++statFrames == 30) {
				unsigned heapKiB = 0;
#ifdef __vita__
				heapKiB = (unsigned) (mallinfo().uordblks / 1024);
#endif
				SDL_LockMutex(job.m_queue.m_mutex);
				unsigned queuedKiB = (unsigned) (job.m_queue.m_bytes / 1024);
				SDL_UnlockMutex(job.m_queue.m_mutex);
				SDL_Log(
					"VideoPlayer: %s avg ms/frame: decode %.1f (decode thread) wait %.1f convert %.1f present %.1f "
					"(budget %.1f), read-ahead %u KiB, audio queued %d KiB, heap %u KiB",
					p_filename,
					job.m_decodeNs / 30.0e6,
					statWaitNs / 30.0e6,
					statConvertNs / 30.0e6,
					statPresentNs / 30.0e6,
					frameDurationNs / 1.0e6,
					queuedKiB,
					audio ? SDL_GetAudioStreamQueued(audio) / 1024 : 0,
					heapKiB
				);
				job.m_decodeNs = 0;
				statWaitNs = statConvertNs = statPresentNs = 0;
				statFrames = 0;
			}
		}

		drainEvents();
	}

	SDL_SetAtomicInt(&job.m_stop, 1);
	if (readerThread) {
		SDL_WaitThread(readerThread, nullptr);
	}
	if (thread) {
		SDL_WaitThread(thread, nullptr);
	}
	while (Packet* packet = PopPacket(&job)) {
		FreePacket(packet);
	}
	if (job.m_queue.m_cond) {
		SDL_DestroyCondition(job.m_queue.m_cond);
	}
	if (job.m_queue.m_mutex) {
		SDL_DestroyMutex(job.m_queue.m_mutex);
	}
	if (job.m_freeSlots) {
		SDL_DestroySemaphore(job.m_freeSlots);
	}
	if (job.m_readySlots) {
		SDL_DestroySemaphore(job.m_readySlots);
	}
	for (int i = 0; i < c_frameSlotCount; i++) {
		FreeFrameSlot(job.m_slots[i]);
	}
	free(rgba);

	if (audio) {
		SDL_DestroyAudioStream(audio);
	}
	Indeo5_Close(decoder);
	return 1;
}
