// SDL's audio driver for VEL OS: /dev/dsp, 48 kHz 16-bit stereo (SDL converts to it). SDL's audio
// thread runs the program's callback and PlayDevice writes each buffer; the write blocks while the
// card's ring is full, which paces the thread. It takes the place of SDL's dummy audio driver
// (SDL_AUDIO_DRIVER_DUMMY), whose file isn't built.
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
    Uint8 *mixbuf; // what the callback fills, spec.size bytes
};

static void VELOS_PlayDevice(SDL_AudioDevice *_this)
{
    struct SDL_PrivateAudioData *h = _this->hidden;
    Uint32 done = 0;
    while (done < _this->spec.size) {
        ssize_t n = write(h->fd, h->mixbuf + done, _this->spec.size - done);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            SDL_OpenedAudioDeviceDisconnected(_this);
            return;
        }
        done += n;
    }
}

static Uint8 *VELOS_GetDeviceBuf(SDL_AudioDevice *_this)
{
    return _this->hidden->mixbuf;
}

static int VELOS_OpenDevice(SDL_AudioDevice *_this, const char *devname)
{
    _this->hidden = SDL_calloc(1, sizeof(*_this->hidden));
    if (!_this->hidden) {
        return SDL_OutOfMemory();
    }
    _this->hidden->fd = open("/dev/dsp", O_WRONLY | O_CLOEXEC);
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
    _this->hidden->mixbuf = SDL_malloc(_this->spec.size);
    if (!_this->hidden->mixbuf) {
        close(_this->hidden->fd);
        SDL_free(_this->hidden);
        _this->hidden = NULL;
        return SDL_OutOfMemory();
    }
    SDL_memset(_this->hidden->mixbuf, _this->spec.silence, _this->spec.size);
    return 0;
}

static void VELOS_CloseDevice(SDL_AudioDevice *_this)
{
    close(_this->hidden->fd); // the card still plays what it has
    SDL_free(_this->hidden->mixbuf);
    SDL_free(_this->hidden);
}

static SDL_bool VELOS_AudioInit(SDL_AudioDriverImpl *impl)
{
    impl->OpenDevice = VELOS_OpenDevice;
    impl->PlayDevice = VELOS_PlayDevice;
    impl->GetDeviceBuf = VELOS_GetDeviceBuf;
    impl->CloseDevice = VELOS_CloseDevice;
    impl->OnlyHasDefaultOutputDevice = SDL_TRUE;
    return SDL_TRUE;
}

AudioBootStrap DUMMYAUDIO_bootstrap = { "velos", "VEL OS /dev/dsp", VELOS_AudioInit, SDL_FALSE };
