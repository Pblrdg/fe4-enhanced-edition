/* FE4 Enhanced Edition - Android SDL2 bootstrap, 0.2 alpha.
 * Uses the LakeSnes core from FE4 PC Port. No game data is bundled.
 * The original project's MIT notices must be retained.
 */
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "snes.h"
#include "sha1.h"
#include "padmap.h"
#include "fe4wide.h"

#define ROM_SHA1 "2b6eb74646a527ba293b0e004db3e0134a28dc6c"
#define ROM_BYTES (8 * 1024 * 1024)
#define RATE 48000
#define FPS 60.0988
static uint32_t wideBuf[FE4WIDE_W * 239];
static int16_t samples[8192 * 2];
static char savepath[1024];

static void save_battery(Snes *s) {
    uint8_t data[8192];
    if (!s || snes_saveBattery(s, NULL) != sizeof(data)) return;
    snes_saveBattery(s, data);
    char tmp[1040];
    snprintf(tmp, sizeof(tmp), "%s.tmp", savepath);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    size_t n = fwrite(data, 1, sizeof(data), f);
    int status = fclose(f);
    if (n == sizeof(data) && status == 0) {
        if (rename(tmp, savepath) != 0) remove(tmp);
    } else remove(tmp);
}
static void load_battery(Snes *s) {
    uint8_t data[8192];
    FILE *f = fopen(savepath, "rb");
    if (!f) return;
    if (fread(data, 1, sizeof(data), f) == sizeof(data) && fgetc(f) == EOF)
        snes_loadBattery(s, data, sizeof(data));
    fclose(f);
}
static SDL_GameController *open_pad(void) {
    for (int i = 0; i < SDL_NumJoysticks(); i++)
        if (SDL_IsGameController(i)) {
            SDL_GameController *g = SDL_GameControllerOpen(i);
            if (g) return g;
        }
    return NULL;
}
static uint16_t buttons(SDL_GameController *g) {
    const Uint8 *k = SDL_GetKeyboardState(NULL);
    const SDL_Scancode keys[12] = {
        SDL_SCANCODE_Z, SDL_SCANCODE_A, SDL_SCANCODE_RSHIFT, SDL_SCANCODE_RETURN,
        SDL_SCANCODE_UP, SDL_SCANCODE_DOWN, SDL_SCANCODE_LEFT, SDL_SCANCODE_RIGHT,
        SDL_SCANCODE_X, SDL_SCANCODE_S, SDL_SCANCODE_Q, SDL_SCANCODE_W
    };
    uint16_t mask = 0;
    for (int b = 0; b < 12; b++)
        if (k[keys[b]] || (g && pad_input_down(g, PAD_DEFAULTS[b]))) mask |= 1u << b;
    if (g) {
        int x = SDL_GameControllerGetAxis(g, SDL_CONTROLLER_AXIS_LEFTX);
        int y = SDL_GameControllerGetAxis(g, SDL_CONTROLLER_AXIS_LEFTY);
        if (y < -16000) mask |= 1u << 4;
        if (y > 16000) mask |= 1u << 5;
        if (x < -16000) mask |= 1u << 6;
        if (x > 16000) mask |= 1u << 7;
    }
    if ((mask & 0x30) == 0x30) mask &= ~0x30;
    if ((mask & 0xc0) == 0xc0) mask &= ~0xc0;
    return mask;
}
int main(int argc, char **argv) {
    (void)argc; (void)argv;
    SDL_SetMainReady();
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0) {
        SDL_Log("SDL_Init: %s", SDL_GetError()); return 1;
    }
    int result = 1;
    const char *error = NULL;
    Snes *s = NULL;
    uint8_t *rom = NULL;
    SDL_Window *window = NULL;
    SDL_Renderer *renderer = NULL;
    SDL_Texture *texture = NULL;
    SDL_GameController *pad = NULL;
    SDL_AudioDeviceID audio = 0;
    const char *dir = SDL_AndroidGetInternalStoragePath();
    char rompath[1024];
    if (!dir || snprintf(rompath, sizeof(rompath), "%s/fe4-naga.sfc", dir) >= (int)sizeof(rompath) ||
        snprintf(savepath, sizeof(savepath), "%s/fe4-naga.srm", dir) >= (int)sizeof(savepath)) {
        error = "Cannot locate app storage."; goto done;
    }
    FILE *f = fopen(rompath, "rb");
    if (!f) { error = "Copy your Project Naga ROM to app storage as fe4-naga.sfc (ADB in this alpha)."; goto done; }
    rom = malloc(ROM_BYTES);
    size_t n = rom ? fread(rom, 1, ROM_BYTES, f) : 0;
    int extra = fgetc(f); fclose(f);
    if (n != ROM_BYTES || extra != EOF) { error = "Expected the 8 MiB headerless Project Naga ROM."; goto done; }
    char hash[41]; sha1(rom, ROM_BYTES, hash);
    if (strcmp(hash, ROM_SHA1)) { error = "ROM SHA-1 does not match the supported Project Naga build."; goto done; }
    if (!fe4wide_patchRom(rom, ROM_BYTES)) { error = "Widescreen patch failed."; goto done; }
    s = snes_init();
    if (!s || !snes_loadRom(s, rom, ROM_BYTES)) { error = "ROM load failed."; goto done; }
    free(rom); rom = NULL;
    load_battery(s);
    fe4wide_attach(s, wideBuf);
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");
    window = SDL_CreateWindow("FE4 Enhanced Edition - 0.2", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, FE4WIDE_W, 224, SDL_WINDOW_FULLSCREEN_DESKTOP);
    if (!window) { error = SDL_GetError(); goto done; }
    renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED);
    if (!renderer) renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
    if (!renderer) { error = SDL_GetError(); goto done; }
    SDL_RenderSetLogicalSize(renderer, FE4WIDE_W, 224);
    texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, FE4WIDE_W, 224);
    if (!texture) { error = SDL_GetError(); goto done; }
    SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_NONE);
    SDL_SetTextureScaleMode(texture, SDL_ScaleModeNearest);
    SDL_AudioSpec want = {0};
    want.freq = RATE; want.format = AUDIO_S16SYS; want.channels = 2; want.samples = 1024;
    audio = SDL_OpenAudioDevice(NULL, 0, &want, NULL, 0);
    if (audio) SDL_PauseAudioDevice(audio, 0);
    else SDL_Log("Audio unavailable: %s", SDL_GetError());
    pad = open_pad();
    int running = 1, paused = 0, frames = 0;
    double carry = 0.0, elapsed = 0.0;
    Uint64 freq = SDL_GetPerformanceFrequency(), last = SDL_GetPerformanceCounter();
    while (running) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT || e.type == SDL_APP_TERMINATING) running = 0;
            if (e.type == SDL_APP_WILLENTERBACKGROUND || e.type == SDL_APP_DIDENTERBACKGROUND) {
                paused = 1; save_battery(s);
                if (audio) { SDL_ClearQueuedAudio(audio); SDL_PauseAudioDevice(audio, 1); }
            }
            if (e.type == SDL_APP_DIDENTERFOREGROUND) {
                paused = 0; elapsed = 0; last = SDL_GetPerformanceCounter();
                if (audio) SDL_PauseAudioDevice(audio, 0);
            }
            if (e.type == SDL_CONTROLLERDEVICEREMOVED && pad && !SDL_GameControllerGetAttached(pad)) {
                SDL_GameControllerClose(pad); pad = NULL;
            }
            if (e.type == SDL_CONTROLLERDEVICEADDED && !pad) pad = open_pad();
            if (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_ESCAPE) running = 0;
        }
        if (!running) break;
        Uint64 now = SDL_GetPerformanceCounter();
        double dt = (double)(now - last) / (double)freq; last = now;
        if (paused) { elapsed = 0; SDL_Delay(20); continue; }
        elapsed += dt > 0.08 ? 0.08 : dt;
        if (elapsed < 1.0 / FPS) { SDL_Delay(1); continue; }
        int steps = 0;
        do {
            uint16_t m = buttons(pad);
            for (int b = 0; b < 12; b++) snes_setButtonState(s, 1, b, (m >> b) & 1);
            snes_runFrame(s);
            double wanted = s->apu->dsp->sampleCount * (RATE / 32040.0) + carry;
            int out = (int)wanted; carry = wanted - out;
            if (out > 8192) out = 8192;
            if (out > 0) {
                snes_setSamples(s, samples, out);
                if (audio && SDL_GetQueuedAudioSize(audio) < RATE * 4 / 10)
                    SDL_QueueAudio(audio, samples, out * 4);
            }
            if (++frames % 120 == 0) save_battery(s);
            elapsed -= 1.0 / FPS;
        } while (++steps < 3 && elapsed >= 1.0 / FPS);
        if (elapsed >= 3.0 / FPS) elapsed = 0;
        SDL_UpdateTexture(texture, NULL, wideBuf, FE4WIDE_W * 4);
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer); SDL_RenderCopy(renderer, texture, NULL, NULL); SDL_RenderPresent(renderer);
    }
    save_battery(s);
    result = 0;
done:
    if (error) { SDL_Log("FE4: %s", error); SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "FE4 Enhanced Edition", error, window); }
    if (pad) SDL_GameControllerClose(pad);
    if (audio) SDL_CloseAudioDevice(audio);
    if (texture) SDL_DestroyTexture(texture);
    if (renderer) SDL_DestroyRenderer(renderer);
    if (window) SDL_DestroyWindow(window);
    if (s) snes_free(s);
    free(rom);
    SDL_Quit();
    return result;
}
