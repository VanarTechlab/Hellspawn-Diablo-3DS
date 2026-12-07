#include "storm/storm_svid.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <vector> /* HS3DS-VIDEO2 */
#include <new> /* HS3DS-VID8c */
#include <algorithm>
#include "game_mode.hpp" /* HS3DS-VIDEO3 */
extern "C" bool HsVidPresentAsync(const unsigned char *px, int pitch, int w, int h, const void *colors); /* HS3DS-VID5e (dx.cpp) */
extern "C" unsigned nds_usec(void); /* HS3DS-VIDM (dx.cpp) */
extern "C" void nds_prof_add(int which, unsigned us);
extern "C" unsigned long long HsVidDecMax;

#ifdef USE_SDL3
#include <SDL3/SDL_error.h>
#include <SDL3/SDL_pixels.h>
#include <SDL3/SDL_rect.h>
#include <SDL3/SDL_render.h>
#include <SDL3/SDL_surface.h>
#include <SDL3/SDL_timer.h>

#ifndef NOSOUND
#include <SDL3/SDL_audio.h>
#include <SDL3_mixer/SDL_mixer.h>
#endif
#else
#include <SDL.h>

#ifndef NOSOUND
#include "utils/aulib.hpp"
#include "utils/push_aulib_decoder.h"
#endif
#endif

#include <SmackerDecoder.h>

#include "engine/assets.hpp"
#include "engine/dx.h"
#include "engine/palette.h"
#include "engine/sound.h"
#include "options.h"
#include "utils/display.h"
#include "utils/log.hpp"
#include "utils/sdl_compat.h"
#include "utils/sdl_wrap.h"
#ifdef __NDS__ /* NDS-DSV: cinematicas propias convertidas para la DSi */
extern "C" int nds_dsv_begin(const char *name, int loop);
extern "C" int nds_dsv_continue(void);
extern "C" void nds_dsv_end(void);
static bool NdsDsvActive;
#endif
#ifdef __NDS__ /* NDS-VIDAUDIO */
#include <cmath>
extern "C" void nds_vid_audio_begin(int rate, int channels, int bits, int vol);
extern "C" void nds_vid_audio_push(const void *data, int bytes);
extern "C" void nds_vid_audio_end(void);
static bool NdsVidAudio;
static int16_t *NdsVidAudioBuf;
#endif

namespace devilution {
namespace {

#ifndef NOSOUND
#ifdef USE_SDL3
SDL_AudioStream *SVidAudioStream;
SDL_AudioDeviceID SVidAudioDevice;
bool SVidAutoStreamEnabled;
#else
std::optional<Aulib::Stream> SVidAudioStream;
PushAulibDecoder *SVidAudioDecoder;
#endif
std::uint8_t SVidAudioDepth;
std::unique_ptr<int16_t[]> SVidAudioBuffer;
#endif

// Smacker's atomic time unit is a one hundred thousand's of a second (i.e. 0.01 millisecond, or 10 microseconds).
// We use SDL ticks for timing, which have millisecond resolution.
// There are 100 Smacker time units in a millisecond.
constexpr uint64_t SmackerTimeUnit = 100;
constexpr uint64_t TimeMsToSmk(uint64_t ms) { return ms * SmackerTimeUnit; }
constexpr uint64_t TimeSmkToMs(uint64_t time) { return time / SmackerTimeUnit; };
uint64_t GetTicksSmk()
{
#if SDL_VERSION_ATLEAST(2, 0, 18) && !defined(USE_SDL3)
	return TimeMsToSmk(SDL_GetTicks64());
#else
	return TimeMsToSmk(SDL_GetTicks());
#endif
}

uint32_t SVidWidth, SVidHeight;
bool SVidLoop;
SmackerHandle SVidHandle;
std::unique_ptr<uint8_t[]> SVidFrameBuffer;
SDLPaletteUniquePtr SVidPalette;
SDLSurfaceUniquePtr SVidSurface;

// The end of the current frame (time in SMK time units from the start of the program).
uint64_t SVidFrameEnd;
// The length of a frame in SMK time units.
uint32_t SVidFrameLength;

bool IsLandscapeFit(unsigned long srcW, unsigned long srcH, unsigned long dstW, unsigned long dstH)
{
	return srcW * dstH > dstW * srcH;
}

#ifdef USE_SDL1
// Whether we've changed the video mode temporarily for SVid.
// If true, we must restore it once the video has finished playing.
bool IsSVidVideoMode = false;

// Set the video mode close to the SVid resolution while preserving aspect ratio.
void TrySetVideoModeToSVidForSDL1()
{
	const SDL_Surface *display = SDL_GetVideoSurface();
#if defined(SDL1_VIDEO_MODE_SVID_FLAGS)
	const int flags = SDL1_VIDEO_MODE_SVID_FLAGS;
#elif defined(SDL1_VIDEO_MODE_FLAGS)
	const int flags = SDL1_VIDEO_MODE_FLAGS;
#else
	const int flags = display->flags;
#endif
#ifdef SDL1_FORCE_SVID_VIDEO_MODE
	IsSVidVideoMode = true;
#else
	IsSVidVideoMode = (flags & (SDL_FULLSCREEN | SDL_NOFRAME)) != 0;
#endif
	if (!IsSVidVideoMode)
		return;

	int w;
	int h;
	if (IsLandscapeFit(SVidWidth, SVidHeight, display->w, display->h)) {
		w = SVidWidth;
		h = SVidWidth * display->h / display->w;
	} else {
		w = SVidHeight * display->w / display->h;
		h = SVidHeight;
	}
#if defined(HELLSPAWN) && defined(__3DS__) /* HS3DS-VIDEOS: el modo de video = tamano del video */
	w = static_cast<int>(SVidWidth);
	h = static_cast<int>(SVidHeight);
#endif

#ifndef SDL1_FORCE_SVID_VIDEO_MODE
	if (!SDL_VideoModeOK(w, h, /*bpp=*/display->format->BitsPerPixel, flags)) {
		IsSVidVideoMode = false;

		// Get available fullscreen/hardware modes
		SDL_Rect **modes = SDL_ListModes(nullptr, flags);

		// Check is there are any modes available.
		if (modes == reinterpret_cast<SDL_Rect **>(0)
		    || modes == reinterpret_cast<SDL_Rect **>(-1)) {
			return;
		}

		// Search for a usable video mode
		bool found = false;
		for (int i = 0; modes[i]; i++) {
			if (modes[i]->w == w || modes[i]->h == h) {
				found = true;
				break;
			}
		}
		if (!found)
			return;
		IsSVidVideoMode = true;
	}
#endif
	SetVideoMode(w, h, display->format->BitsPerPixel, flags);
}
#endif

#ifndef NOSOUND
// Returns the volume scaled to [0.0F, 1.0F] range.
float GetVolume() { return static_cast<float>(*GetOptions().Audio.soundVolume - VOLUME_MIN) / -VOLUME_MIN; }

bool ShouldPushAudioData()
{
#ifdef USE_SDL3
	return SVidAudioStream != nullptr && SVidAutoStreamEnabled;
#else
	return SVidAudioStream && SVidAudioStream->isPlaying();
#endif
}
#endif

bool SVidLoadNextFrame()
{
	if (Smacker_GetCurrentFrameNum(SVidHandle) >= Smacker_GetNumFrames(SVidHandle)) {
		if (!SVidLoop) {
			return false;
		}

		Smacker_Rewind(SVidHandle);
	}

	SVidFrameEnd += SVidFrameLength;

#if defined(HELLSPAWN) && defined(__3DS__)
	const unsigned hsD0 = nds_usec(); /* HS3DS-VIDM2 */
#endif
	Smacker_GetNextFrame(SVidHandle);
	Smacker_GetFrame(SVidHandle, SVidFrameBuffer.get());
#if defined(HELLSPAWN) && defined(__3DS__)
	{
		const unsigned hsD = nds_usec() - hsD0;
		nds_prof_add(2, hsD);
		nds_prof_add(11, 1);
		if (hsD > HsVidDecMax)
			HsVidDecMax = hsD;
	}
#endif

	return true;
}

void UpdatePalette()
{
	constexpr size_t NumColors = 256;
	uint8_t paletteData[NumColors * 3];
	Smacker_GetPalette(SVidHandle, paletteData);

	SDL_Color *colors = SVidPalette->colors;
	for (unsigned i = 0; i < NumColors; ++i) {
		colors[i].r = paletteData[i * 3];
		colors[i].g = paletteData[(i * 3) + 1];
		colors[i].b = paletteData[(i * 3) + 2];
#ifndef USE_SDL1
		colors[i].a = SDL_ALPHA_OPAQUE;
#endif
	}

#ifdef USE_SDL1
#if SDL1_VIDEO_MODE_BPP == 8
	// When the video surface is 8bit, we need to set the output palette.
	SDL_SetColors(SDL_GetVideoSurface(), colors, 0, NumColors);
#endif
	if (SDL_SetPalette(SVidSurface.get(), SDL_LOGPAL, colors, 0, NumColors) <= 0) {
		ErrSdl();
	}
#else
	if (!SDLC_SetSurfacePalette(SVidSurface.get(), SVidPalette.get())) {
		ErrSdl();
	}

	const SDL_Surface *surface = GetOutputSurface();
	if (SDLC_SURFACE_BITSPERPIXEL(surface) == 8) {
		if (!SDLC_SetSurfacePalette(GetOutputSurface(), SVidPalette.get())) {
			ErrSdl();
		}
	}
#endif
}

#ifdef __NDS__ /* NDS-FRONT: el video se reduce en la capa SDL */
extern "C" void nds_ui_frame_scaled(const unsigned char *pixels, int pitch, int w, int h);
#endif
bool BlitFrame()
{
#if defined(HELLSPAWN) && defined(__3DS__) /* HS3DS-VID5f: modelos viejos, pantalla en el nucleo 1 */
	if (HsVidPresentAsync(static_cast<const unsigned char *>(SVidSurface->pixels), SVidSurface->pitch,
	        static_cast<int>(SVidWidth), static_cast<int>(SVidHeight), SVidPalette->colors))
		return true;
#endif
#ifdef __NDS__
	nds_ui_frame_scaled(static_cast<const unsigned char *>(SVidSurface->pixels), SVidSurface->pitch, static_cast<int>(SVidWidth), static_cast<int>(SVidHeight));
	RenderPresent();
	return true;
#endif
#ifndef USE_SDL1
	if (renderer != nullptr) {
		if (
#ifdef USE_SDL3
		    !SDL_BlitSurface(SVidSurface.get(), nullptr, GetOutputSurface(), nullptr)
#else
		    SDL_BlitSurface(SVidSurface.get(), nullptr, GetOutputSurface(), nullptr) <= -1
#endif
		) {
			Log("{}", SDL_GetError());
			return false;
		}
	} else
#endif
	{
		SDL_Surface *outputSurface = GetOutputSurface();
#ifdef USE_SDL1
		const bool isIndexedOutputFormat = SDLBackport_IsPixelFormatIndexed(outputSurface->format);
#else

#ifdef USE_SDL3
		const SDL_PixelFormat wndFormat = SDL_GetWindowPixelFormat(ghMainWnd);
#else
		const Uint32 wndFormat = SDL_GetWindowPixelFormat(ghMainWnd);
#endif
		const bool isIndexedOutputFormat = SDL_ISPIXELFORMAT_INDEXED(wndFormat);
#endif
		SDL_Rect outputRect;
		if (isIndexedOutputFormat) {
			// Cannot scale if the output format is indexed (8-bit palette).
			outputRect.w = static_cast<int>(SVidWidth);
			outputRect.h = static_cast<int>(SVidHeight);
		} else if (IsLandscapeFit(SVidWidth, SVidHeight, outputSurface->w, outputSurface->h)) {
			outputRect.w = outputSurface->w;
			outputRect.h = SVidHeight * outputSurface->w / SVidWidth;
		} else {
			outputRect.w = SVidWidth * outputSurface->h / SVidHeight;
			outputRect.h = outputSurface->h;
		}
		outputRect.x = (outputSurface->w - outputRect.w) / 2;
		outputRect.y = (outputSurface->h - outputRect.h) / 2;

		if (isIndexedOutputFormat
		    || outputSurface->w == static_cast<int>(SVidWidth)
		    || outputSurface->h == static_cast<int>(SVidHeight)) {
			if (
#ifdef USE_SDL3
			    !SDL_BlitSurface(SVidSurface.get(), nullptr, outputSurface, &outputRect)
#else
			    SDL_BlitSurface(SVidSurface.get(), nullptr, outputSurface, &outputRect) <= -1
#endif
			) {
				ErrSdl();
			}
		} else {
			// The source surface is always 8-bit, and the output surface is never 8-bit in this branch.
			// We must convert to the output format before calling SDL_BlitScaled.
#ifdef USE_SDL1
			SDLSurfaceUniquePtr converted = SDLWrap::ConvertSurface(SVidSurface.get(), ghMainWnd->format, 0);
#else
			SDLSurfaceUniquePtr converted = SDLWrap::ConvertSurfaceFormat(SVidSurface.get(), wndFormat, 0);
#endif
			if (
#ifdef USE_SDL3
			    SDL_BlitSurfaceScaled(converted.get(), nullptr, outputSurface, &outputRect, SDL_SCALEMODE_LINEAR)
#else
			    SDL_BlitScaled(converted.get(), nullptr, outputSurface, &outputRect) <= -1
#endif
			) {
				Log("{}", SDL_GetError());
				return false;
			}
		}
	}

	RenderPresent();
	return true;
}

#if defined(USE_SDL3) && !defined(NOSOUND)
void SVidInitAudioStream(const SmackerAudioInfo &audioInfo)
{
	SVidAutoStreamEnabled = diablo_is_focused();
	SDL_AudioSpec srcSpec = {};
	srcSpec.channels = static_cast<int>(audioInfo.nChannels);
	srcSpec.freq = static_cast<int>(audioInfo.sampleRate);
	srcSpec.format = audioInfo.bitsPerSample == 8 ? SDL_AUDIO_U8 : SDL_AUDIO_S16LE;
	SVidAudioStream = SDL_CreateAudioStream(&srcSpec, /*dstSpec=*/&srcSpec);
	if (SVidAudioStream == nullptr) {
		LogError(LogCategory::Audio, "SDL_CreateAudioStream (from SVidPlayBegin): {}", SDL_GetError());
		SDL_ClearError();
		SVidAudioStream = nullptr;
		return;
	}
	// We open our own audio device since the one created by SDL3_mixer isn't sufficient.
	SVidAudioDevice = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, nullptr);
	if (SVidAudioDevice == 0) {
		LogError(LogCategory::Audio, "SDL_OpenAudioDevice (from SVidPlayBegin): {}", SDL_GetError());
		SDL_ClearError();
		SDL_DestroyAudioStream(SVidAudioStream);
		SVidAudioStream = nullptr;
		return;
	}
	if (!SDL_BindAudioStream(SVidAudioDevice, SVidAudioStream)) {
		LogError(LogCategory::Audio, "SDL_BindAudioStream (from SVidPlayBegin): {}", SDL_GetError());
		SDL_ClearError();
		SDL_CloseAudioDevice(SVidAudioDevice);
		SVidAudioDevice = 0;
		SDL_DestroyAudioStream(SVidAudioStream);
		SVidAudioStream = nullptr;
		return;
	}
	if (!SDL_SetAudioStreamGain(SVidAudioStream, GetVolume())) {
		LogWarn(LogCategory::Audio, "SDL_SetAudioStreamGain (from SVidPlayBegin): {}", SDL_GetError());
		SDL_ClearError();
	}
}
#endif

} // namespace

#if defined(HELLSPAWN) && !defined(__NDS__) /* HS3DS-VIDEO2: video pequeno entero en memoria */
std::vector<uint8_t> HsVidMem;
#endif
#if defined(HELLSPAWN) && defined(__3DS__)
void HsLog(const char *fmt, ...); /* HS3DS-REGISTRO (dx.cpp) */
bool HsIsOld(); /* HS3DS-VID4a (dx.cpp) */
#define HS_VID_SKIP_AUDIO (!HsIsOld()) /* HS3DS-VID4: en los viejos el sonido no se salta */
#else
#define HS_VID_SKIP_AUDIO true
#endif
#if defined(HELLSPAWN) && defined(__3DS__)
#define HSLOG(...) HsLog(__VA_ARGS__)
#else
#define HSLOG(...) ((void)0)
#endif
#if defined(HELLSPAWN) && defined(__3DS__) && defined(USE_SDL1) /* HS3DS-VID8: lectura con bufer de 64 KB */
struct HsBufRW {
	SDL_RWops *src;
	long filePos; /* posicion en el archivo del inicio de buf */
	int pos;
	int len;
	uint8_t buf[64 * 1024];
};

int SDLCALL HsBufSeek(SDL_RWops *rw, int offset, int whence)
{
	auto *b = static_cast<HsBufRW *>(rw->hidden.unknown.data1);
	long target;
	if (whence == RW_SEEK_SET) {
		target = offset;
	} else if (whence == RW_SEEK_CUR) {
		target = b->filePos + b->pos + offset;
	} else {
		const int r = SDL_RWseek(b->src, offset, whence);
		if (r < 0)
			return r;
		b->filePos = r;
		b->pos = 0;
		b->len = 0;
		return r;
	}
	if (target >= b->filePos && target <= b->filePos + b->len) {
		b->pos = static_cast<int>(target - b->filePos);
		return static_cast<int>(target);
	}
	const int r = SDL_RWseek(b->src, static_cast<int>(target), RW_SEEK_SET);
	if (r < 0)
		return r;
	b->filePos = r;
	b->pos = 0;
	b->len = 0;
	return r;
}

int SDLCALL HsBufRead(SDL_RWops *rw, void *ptr, int size, int maxnum)
{
	auto *b = static_cast<HsBufRW *>(rw->hidden.unknown.data1);
	if (size <= 0 || maxnum <= 0)
		return 0;
	const int total = size * maxnum;
	auto *out = static_cast<uint8_t *>(ptr);
	int got = 0;
	while (got < total) {
		if (b->pos >= b->len) {
			b->filePos += b->len;
			b->pos = 0;
			b->len = 0;
			if (total - got >= static_cast<int>(sizeof(b->buf))) { /* lectura grande: directa */
				const int n = SDL_RWread(b->src, out + got, 1, total - got);
				if (n <= 0)
					break;
				got += n;
				b->filePos += n;
				continue;
			}
			const int n = SDL_RWread(b->src, b->buf, 1, static_cast<int>(sizeof(b->buf)));
			if (n <= 0)
				break;
			b->len = n;
		}
		const int c = std::min(b->len - b->pos, total - got);
		std::memcpy(out + got, b->buf + b->pos, c);
		b->pos += c;
		got += c;
	}
	return got / size;
}

int SDLCALL HsBufWrite(SDL_RWops *, const void *, int, int)
{
	return 0;
}

int SDLCALL HsBufClose(SDL_RWops *rw)
{
	auto *b = static_cast<HsBufRW *>(rw->hidden.unknown.data1);
	int r = 0;
	if (b != nullptr) {
		r = SDL_RWclose(b->src);
		delete b;
	}
	SDL_FreeRW(rw);
	return r;
}

SDL_RWops *HsBufferedRW(SDL_RWops *src)
{
	auto *b = new (std::nothrow) HsBufRW;
	if (b == nullptr)
		return src;
	SDL_RWops *rw = SDL_AllocRW();
	if (rw == nullptr) {
		delete b;
		return src;
	}
	b->src = src;
	b->pos = 0;
	b->len = 0;
	b->filePos = SDL_RWtell(src);
	if (b->filePos < 0)
		b->filePos = 0;
	rw->seek = HsBufSeek;
	rw->read = HsBufRead;
	rw->write = HsBufWrite;
	rw->close = HsBufClose;
	rw->hidden.unknown.data1 = b;
	return rw;
}
#endif

bool SVidPlayBegin(const char *filename, int flags)
{
	HSLOG("video empieza %s", filename); /* HS3DS-REGISTRO */
	if ((flags & 0x10000) != 0 || (flags & 0x20000000) != 0) {
		return false;
	}

	SVidLoop = false;
	if ((flags & 0x40000) != 0)
		SVidLoop = true;
#ifdef __NDS__ /* NDS-DSV: si hay version convertida (.dsv) se usa esa */
	NdsDsvActive = nds_dsv_begin(filename, SVidLoop ? 1 : 0) != 0;
	if (NdsDsvActive)
		return true;
#endif
	// 0x8 // Non-interlaced
	// 0x200, 0x800 // Upscale video
	// 0x80000 // Center horizontally
	// 0x100000 // Disable video
	// 0x800000 // Edge detection
	// 0x200800 // Clear FB

	auto *videoStream = OpenAssetAsSdlRwOps(filename);
#if defined(HELLSPAWN) && !defined(__NDS__) /* HS3DS-VIDEO2 */
	if (videoStream != nullptr) {
		const long hsSize = static_cast<long>(SDL_RWseek(videoStream, 0, RW_SEEK_END));
		SDL_RWseek(videoStream, 0, RW_SEEK_SET);
		if (gbRunGame && hsSize > 0 && hsSize <= 4L * 1024 * 1024) { /* HS3DS-VIDEO3: solo en partida */
			HsVidMem.resize(static_cast<size_t>(hsSize));
			size_t hsGot = 0;
			while (hsGot < HsVidMem.size()) {
				const int n = static_cast<int>(SDL_RWread(videoStream, HsVidMem.data() + hsGot, 1, HsVidMem.size() - hsGot));
				if (n <= 0)
					break;
				hsGot += static_cast<size_t>(n);
			}
			if (hsGot == HsVidMem.size()) {
				SDL_RWclose(videoStream);
				videoStream = SDL_RWFromConstMem(HsVidMem.data(), static_cast<int>(HsVidMem.size()));
			} else {
				HsVidMem.clear();
				SDL_RWseek(videoStream, 0, RW_SEEK_SET);
			}
		}
	}
#endif
#if defined(HELLSPAWN) && defined(__3DS__) && defined(USE_SDL1) /* HS3DS-VID8b */
	if (videoStream != nullptr && HsVidMem.empty() && HsIsOld())
		videoStream = HsBufferedRW(videoStream);
#endif
	SVidHandle = Smacker_Open(videoStream);
	if (!SVidHandle.isValid) {
		return false;
	}

#ifndef NOSOUND
	const bool enableAudio = (flags & 0x1000000) == 0;

	auto audioInfo = Smacker_GetAudioTrackDetails(SVidHandle, 0);
	LogVerbose(LogCategory::Audio, "SVid audio depth={} channels={} rate={}", audioInfo.bitsPerSample, audioInfo.nChannels, audioInfo.sampleRate);

	if (enableAudio && audioInfo.bitsPerSample != 0) {
		sound_stop(); // Stop in-progress music and sound effects

		SVidAudioDepth = audioInfo.bitsPerSample;
		SVidAudioBuffer = std::unique_ptr<int16_t[]> { new int16_t[audioInfo.idealBufferSize / 2] };

#ifndef USE_SDL3
		auto decoder = std::make_unique<PushAulibDecoder>(audioInfo.nChannels, audioInfo.sampleRate);
		SVidAudioDecoder = decoder.get();
		SVidAudioStream.emplace(/*rwops=*/nullptr, std::move(decoder), CreateAulibResampler(audioInfo.sampleRate), /*closeRw=*/false);
		SVidAudioStream->setVolume(GetVolume());
#endif

#ifdef USE_SDL3
		SVidInitAudioStream(audioInfo);
#else
		if (!diablo_is_focused())
			SVidMute();
		if (!SVidAudioStream->open()) {
			LogError(LogCategory::Audio, "Aulib::Stream::open (from SVidPlayBegin): {}", SDL_GetError());
			SVidAudioStream = std::nullopt;
			SVidAudioDecoder = nullptr;
		}
		if (!SVidAudioStream->play()) {
			LogError(LogCategory::Audio, "Aulib::Stream::play (from SVidPlayBegin): {}", SDL_GetError());
			SVidAudioStream = std::nullopt;
			SVidAudioDecoder = nullptr;
		}
#endif
	}
#endif

#ifdef __NDS__ /* NDS-VIDAUDIO */
	{
		const auto info = Smacker_GetAudioTrackDetails(SVidHandle, 0);
		NdsVidAudio = (flags & 0x1000000) == 0 && info.bitsPerSample != 0 && gbSndInited && gbSoundOn;
		if (NdsVidAudio) {
			NdsVidAudioBuf = new int16_t[info.idealBufferSize / 2 + 2];
			const int v = *GetOptions().Audio.soundVolume;
			const float lin = std::pow(10.F, ((static_cast<float>(v - VOLUME_MIN) / -VOLUME_MIN) * 10000.F - 10000.F) / 3321.9281F);
			nds_vid_audio_begin(static_cast<int>(info.sampleRate), info.nChannels, info.bitsPerSample, static_cast<int>(lin * 127.F));
		}
	}
#endif
	// SMK format internally defines the frame rate as the frame duration
	// in either milliseconds or SMK time units (0.01ms). The library converts it
	// to FPS, which is always an integer, and here we convert it back to SMK time units.
	SVidFrameLength = 100000 / static_cast<uint32_t>(Smacker_GetFrameRate(SVidHandle));
	Smacker_GetFrameSize(SVidHandle, SVidWidth, SVidHeight);

#ifndef USE_SDL1
	if (renderer != nullptr) {
		const int renderWidth = static_cast<int>(SVidWidth);
		const int renderHeight = static_cast<int>(SVidHeight);
		texture = SDLWrap::CreateTexture(renderer, DEVILUTIONX_DISPLAY_TEXTURE_FORMAT, SDL_TEXTUREACCESS_STREAMING, renderWidth, renderHeight);
		if (
#ifdef USE_SDL3
		    !SDL_SetRenderLogicalPresentation(renderer, renderWidth, renderHeight,
		        *GetOptions().Graphics.integerScaling ? SDL_LOGICAL_PRESENTATION_INTEGER_SCALE : SDL_LOGICAL_PRESENTATION_LETTERBOX)
#else
		    SDL_RenderSetLogicalSize(renderer, renderWidth, renderHeight) <= -1
#endif
		) {
			ErrSdl();
		}
	}
#if defined(DEVILUTIONX_DISPLAY_PIXELFORMAT) && DEVILUTIONX_DISPLAY_PIXELFORMAT == SDL_PIXELFORMAT_INDEX8
	else {
		const Size windowSize = { static_cast<int>(SVidWidth), static_cast<int>(SVidHeight) };
		SDL_DisplayMode nearestDisplayMode = GetNearestDisplayMode(windowSize, DEVILUTIONX_DISPLAY_PIXELFORMAT);
#ifdef USE_SDL3
		if (!SDL_SetWindowFullscreenMode(ghMainWnd, &nearestDisplayMode)) {
#else
		if (SDL_SetWindowDisplayMode(ghMainWnd, &nearestDisplayMode) != 0) {
#endif
			ErrSdl();
		}
	}
#endif
#else
	TrySetVideoModeToSVidForSDL1();
#endif

	// Set the background to black.
	SDL_FillSurfaceRect(GetOutputSurface(), nullptr, 0x000000);

	// The buffer for the frame. It is not the same as the SDL surface because the SDL surface also has pitch padding.
	SVidFrameBuffer = std::unique_ptr<uint8_t[]> { new uint8_t[static_cast<size_t>(SVidWidth * SVidHeight)] };

	// Decode first frame.
	Smacker_GetNextFrame(SVidHandle);
	Smacker_GetFrame(SVidHandle, SVidFrameBuffer.get());

	// Create the surface from the frame buffer data.
	// It will be rendered in `SVidPlayContinue`, called immediately after this function.
	// Subsequents frames will also be copied to this surface.
	SVidSurface = SDLWrap::CreateRGBSurfaceWithFormatFrom(
	    reinterpret_cast<void *>(SVidFrameBuffer.get()),
	    static_cast<int>(SVidWidth),
	    static_cast<int>(SVidHeight),
	    8,
	    static_cast<int>(SVidWidth),
	    SDL_PIXELFORMAT_INDEX8);

	SVidPalette = SDLWrap::AllocPalette();
	UpdatePalette();

	SVidFrameEnd = GetTicksSmk() + SVidFrameLength;

	return true;
}

#ifdef __NDS__ /* NDS-VIDEO: el DSi no llega a tiempo; mejor todos los fotogramas, mas despacio */
const bool &NdsAllowFrameSkip = NdsVidAudio; /* NDS-VIDAUDIO: con sonido, el audio marca el ritmo */
#else
constexpr bool NdsAllowFrameSkip = true;
#endif
#if defined(HELLSPAWN) && !defined(__NDS__) /* HS3DS-VIDEO: margen de 1 fotograma antes de saltar */
#define HsSkipMargin SVidFrameLength
#else
#define HsSkipMargin 0
#endif
bool SVidPlayContinue()
{
#ifdef __NDS__ /* NDS-DSV */
	if (NdsDsvActive)
		return nds_dsv_continue() != 0;
#endif
	if (Smacker_DidPaletteChange(SVidHandle)) {
		UpdatePalette();
	}
#ifdef __NDS__ /* NDS-VIDAUDIO: el audio de cada fotograma va siempre, aunque el video se salte */
	if (NdsVidAudio) {
		const auto len = Smacker_GetAudioData(SVidHandle, 0, NdsVidAudioBuf);
		if (len > 0)
			nds_vid_audio_push(NdsVidAudioBuf, static_cast<int>(len));
	}
#endif

	if (NdsAllowFrameSkip && HS_VID_SKIP_AUDIO && GetTicksSmk() >= SVidFrameEnd + HsSkipMargin) { /* HS3DS-VID4b */
#if defined(USE_SDL3) && !defined(NOSOUND)
		if (ShouldPushAudioData()) SDL_ClearAudioStream(SVidAudioStream);
#endif
		return SVidLoadNextFrame(); // Skip video and audio if the system is to slow
	}

#ifndef NOSOUND
	if (ShouldPushAudioData()) {
		std::int16_t *buf = SVidAudioBuffer.get();
		const auto len = Smacker_GetAudioData(SVidHandle, 0, buf);
#ifdef USE_SDL3
		if (!SDL_PutAudioStreamData(SVidAudioStream, buf, static_cast<int>(len))) {
			LogError(LogCategory::Audio, "SDL_PutAudioStreamData (from SVidPlayContinue): {}", SDL_GetError());
			SDL_ClearError();
			SDL_DestroyAudioStream(SVidAudioStream);
			SVidAudioStream = nullptr;
		}
#else
		if (SVidAudioDepth == 16) {
			SVidAudioDecoder->PushSamples(buf, len / 2);
		} else {
			SVidAudioDecoder->PushSamples(reinterpret_cast<const std::uint8_t *>(buf), len);
		}
#endif
	}
#endif

	if (NdsAllowFrameSkip && GetTicksSmk() >= SVidFrameEnd + HsSkipMargin) {
#if defined(HELLSPAWN) && defined(__3DS__)
		nds_prof_add(5, 1); /* HS3DS-VIDM3: imagen saltada */
#endif
		return SVidLoadNextFrame(); // Skip video if the system is to slow
	}

#if defined(HELLSPAWN) && defined(__3DS__)
	const unsigned hsB0 = nds_usec(); /* HS3DS-VIDM3 */
#endif
	if (!BlitFrame())
		return false;
#if defined(HELLSPAWN) && defined(__3DS__)
	nds_prof_add(3, nds_usec() - hsB0);
#endif

	const uint64_t now = GetTicksSmk();
	if (now < SVidFrameEnd) {
		SDL_Delay(static_cast<Uint32>(TimeSmkToMs(SVidFrameEnd - now))); // wait with next frame if the system is too fast
	}

	return SVidLoadNextFrame();
}

void SVidPlayEnd()
{
	HSLOG("video: fin (empieza)"); /* HS3DS-REGISTRO2 */
#ifdef __NDS__ /* NDS-DSV */
	if (NdsDsvActive) {
		nds_dsv_end();
		NdsDsvActive = false;
		return;
	}
#endif
#ifndef NOSOUND
	if (SVidAudioStream) {
#ifdef USE_SDL3
		SDL_DestroyAudioStream(SVidAudioStream);
		SVidAudioStream = nullptr;
		if (SVidAudioDevice != 0) {
			SDL_CloseAudioDevice(SVidAudioDevice);
			SVidAudioDevice = 0;
		}
#else
		SVidAudioStream = std::nullopt;
		SVidAudioDecoder = nullptr;
#endif
		SVidAudioBuffer = nullptr;
	}
#endif

	HSLOG("video: sonido cerrado"); /* HS3DS-REGISTRO3 */
	if (SVidHandle.isValid)
		Smacker_Close(SVidHandle);
	HSLOG("video: archivo cerrado");
#if defined(HELLSPAWN) && !defined(__NDS__) /* HS3DS-VIDEO2 */
	HsVidMem.clear();
	HsVidMem.shrink_to_fit();
#endif

	SVidPalette = nullptr;
#ifdef __NDS__
	nds_ui_frame_scaled(nullptr, 0, 0, 0);
	if (NdsVidAudio) { /* NDS-VIDAUDIO */
		nds_vid_audio_end();
		NdsVidAudio = false;
	}
	delete[] NdsVidAudioBuf;
	NdsVidAudioBuf = nullptr;
#endif
	SVidSurface = nullptr;
	SVidFrameBuffer = nullptr;

#ifndef USE_SDL1
	if (renderer != nullptr) {
		texture = SDLWrap::CreateTexture(renderer, DEVILUTIONX_DISPLAY_TEXTURE_FORMAT, SDL_TEXTUREACCESS_STREAMING, gnScreenWidth, gnScreenHeight);
		if (
#ifdef USE_SDL3
		    !SDL_SetRenderLogicalPresentation(renderer, gnScreenWidth, gnScreenHeight,
		        *GetOptions().Graphics.integerScaling ? SDL_LOGICAL_PRESENTATION_INTEGER_SCALE : SDL_LOGICAL_PRESENTATION_LETTERBOX)
#else
		    SDL_RenderSetLogicalSize(renderer, gnScreenWidth, gnScreenHeight) <= -1
#endif
		) {
			ErrSdl();
		}
	}
#if defined(DEVILUTIONX_DISPLAY_PIXELFORMAT) && DEVILUTIONX_DISPLAY_PIXELFORMAT == SDL_PIXELFORMAT_INDEX8
	else {
		const Size windowSize = { static_cast<int>(gnScreenWidth), static_cast<int>(gnScreenHeight) };
		SDL_DisplayMode nearestDisplayMode = GetNearestDisplayMode(windowSize, DEVILUTIONX_DISPLAY_PIXELFORMAT);
#ifdef USE_SDL3
		if (!SDL_SetWindowFullscreenMode(ghMainWnd, &nearestDisplayMode)) {
#else
		if (SDL_SetWindowDisplayMode(ghMainWnd, &nearestDisplayMode) != 0) {
#endif
			ErrSdl();
		}
	}
#endif
#else
	if (IsSVidVideoMode) {
		SetVideoModeToPrimary(IsFullScreen(), gnScreenWidth, gnScreenHeight);
		IsSVidVideoMode = false;
	}
#endif
}

void SVidMute()
{
#ifndef NOSOUND
#ifdef USE_SDL3
	SVidAutoStreamEnabled = false;
#else
	if (SVidAudioStream)
		SVidAudioStream->mute();
#endif
#endif
}

void SVidUnmute()
{
#ifndef NOSOUND
#ifdef USE_SDL3
	if (SVidAudioStream != nullptr) SVidAutoStreamEnabled = true;
#else
	if (SVidAudioStream)
		SVidAudioStream->unmute();
#endif
#endif
}

} // namespace devilution
