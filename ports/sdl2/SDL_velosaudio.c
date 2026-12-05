// SDL's audio driver for VEL OS: /dev/dsp, 48 kHz 16-bit stereo (SDL converts to it). SDL is built
// without threads, so there is no audio thread: the video driver's PumpEvents, which SDL_PollEvent
// runs every frame of a game, calls VELOS_PumpAudio, and that runs the program's callback for as
// long as the card takes more without waiting (like SDL's emscripten driver). It takes the place of
// SDL's dummy audio driver (SDL_AUDIO_DRIVER_DUMMY), whose file isn't built.
// shortcut: a program that never pumps events (no window) plays nothing; threads would fix it
#include "../../SDL_internal.h"
#include "SDL_audio.h"
#include "../SDL_audio_c.h"
#include "../SDL_sysaudio.h"
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

struct SDL_PrivateAudioData
{
    int fd;
    Uint32 offset, left; // the part of work_buffer the card hasn't taken yet
};

static SDL_AudioDevice *the_device; // /dev/dsp has one writer at a time

// the next spec.size bytes for the card into work_buffer, from the callback (converted if need be)
static void Fill(SDL_AudioDevice *dev)
{
    SDL_AudioCallback callback = dev->callbackspec.callback;
    void *udata = dev->callbackspec.userdata;
    if (!dev->stream) {
        SDL_LockMutex(dev->mixer_lock);
        callback(udata, dev->work_buffer, dev->spec.size);
        SDL_UnlockMutex(dev->mixer_lock);
        return;
    }
    while (SDL_AudioStreamAvailable(dev->stream) < (int)dev->spec.size) {
        SDL_LockMutex(dev->mixer_lock);
        callback(udata, dev->work_buffer, dev->callbackspec.size);
        SDL_UnlockMutex(dev->mixer_lock);
        if (SDL_AudioStreamPut(dev->stream, dev->work_buffer, dev->callbackspec.size) < 0) {
            SDL_AudioStreamClear(dev->stream);
            SDL_AtomicSet(&dev->enabled, 0);
            break;
        }
    }
    if (SDL_AudioStreamGet(dev->stream, dev->work_buffer, dev->spec.size) != (int)dev->spec.size) {
        SDL_memset(dev->work_buffer, dev->spec.silence, dev->spec.size);
    }
}

void VELOS_PumpAudio(void)
{
    SDL_AudioDevice *dev = the_device;
    if (!dev || !SDL_AtomicGet(&dev->enabled) || SDL_AtomicGet(&dev->paused)) {
        return; // paused: the card plays out what it has, then stops
    }
    struct SDL_PrivateAudioData *h = dev->hidden;
    for (;;) {
        if (h->left == 0) {
            Fill(dev);
            h->offset = 0;
            h->left = dev->spec.size;
        }
        ssize_t n = write(h->fd, dev->work_buffer + h->offset, h->left);
        if (n <= 0) {
            break; // EAGAIN: the card's ring is full
        }
        h->offset += n;
        h->left -= n;
    }
}

static int VELOS_OpenDevice(SDL_AudioDevice *_this, const char *devname)
{
    if (the_device) {
        return SDL_SetError("VEL OS: one audio device at a time");
    }
    _this->hidden = SDL_calloc(1, sizeof(*_this->hidden));
    if (!_this->hidden) {
        return SDL_OutOfMemory();
    }
    _this->hidden->fd = open("/dev/dsp", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (_this->hidden->fd < 0) {
        int err = errno;
        SDL_free(_this->hidden);
        _this->hidden = NULL;
        return SDL_SetError("VEL OS: cannot open /dev/dsp: %s", strerror(err));
    }
    _this->spec.freq = 48000;
    _this->spec.format = AUDIO_S16LSB;
    _this->spec.channels = 2;
    SDL_CalculateAudioSpec(&_this->spec);
    the_device = _this;
    return 0;
}

static void VELOS_CloseDevice(SDL_AudioDevice *_this)
{
    close(_this->hidden->fd); // the card still plays what it has
    SDL_free(_this->hidden);
    if (the_device == _this) {
        the_device = NULL;
    }
}

static SDL_bool VELOS_AudioInit(SDL_AudioDriverImpl *impl)
{
    impl->OpenDevice = VELOS_OpenDevice;
    impl->CloseDevice = VELOS_CloseDevice;
    impl->ProvidesOwnCallbackThread = SDL_TRUE; // VELOS_PumpAudio
    impl->OnlyHasDefaultOutputDevice = SDL_TRUE;
    return SDL_TRUE;
}

AudioBootStrap DUMMYAUDIO_bootstrap = { "velos", "VEL OS /dev/dsp", VELOS_AudioInit, SDL_FALSE };
