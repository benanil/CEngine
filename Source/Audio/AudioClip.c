#include "AudioInternal.h"

#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_iostream.h>

#include "Include/Memory.h"
#include "Include/Platform.h"
#include "Include/FileSystem.h"
#include "Include/Random.h"

#define QOA_IMPLEMENTATION
#define QOA_NO_STDIO
#define QOA_MALLOC(sz) AllocTLSF(sz)
#define QOA_FREE(p)    DeAllocTLSF(p)
#include "Extern/qoa.h"

#if AX_AUDIO_BAKE
    #define STB_VORBIS_HEADER_ONLY
    #define STB_VORBIS_NO_STDIO
    #define STB_VORBIS_NO_PUSHDATA_API
    #include "Extern/stb/stb_vorbis.c"

    #define DR_MP3_IMPLEMENTATION
    #define DR_MP3_NO_STDIO
    #include "Extern/dr_mp3.h"
#endif

#define AUDIO_VORBIS_ALLOC_SIZE (1024 * 1024)
#define AUDIO_MAX_BAKE_SECONDS  (60 * 20)

AudioClip g_AudioClips[AUDIO_MAX_CLIPS];
u32       g_AudioNumClips;

#if AX_AUDIO_BAKE

// out: interleaved s16 at AUDIO_SAMPLE_RATE with 1 or 2 channels (SDL_malloc'd), false on failure
static bool ConvertToEngineFormat(const SDL_AudioSpec* srcSpec, const u8* src, s32 srcLen,
                                  s16** outSamples, u32* outFrames, u16* outChannels)
{
    SDL_AudioSpec dstSpec = { SDL_AUDIO_S16, Mins32(srcSpec->channels, 2), AUDIO_SAMPLE_RATE };
    u8* dst = NULL;
    s32 dstLen = 0;
    if (!SDL_ConvertAudioSamples(srcSpec, src, srcLen, &dstSpec, &dst, &dstLen)) {
        AX_WARN("audio convert failed: %s", SDL_GetError());
        return false;
    }
    *outSamples  = (s16*)dst;
    *outChannels = (u16)dstSpec.channels;
    *outFrames   = (u32)dstLen / (sizeof(s16) * (u32)dstSpec.channels);
    return true;
}

static bool DecodeWav(const char* path, s16** outSamples, u32* outFrames, u16* outChannels)
{
    SDL_AudioSpec spec;
    u8* buffer = NULL;
    u32 length = 0;
    if (!SDL_LoadWAV(path, &spec, &buffer, &length)) {
        AX_WARN("audio wav load failed %s: %s", path, SDL_GetError());
        return false;
    }
    bool ok = ConvertToEngineFormat(&spec, buffer, (s32)length, outSamples, outFrames, outChannels);
    SDL_free(buffer);
    return ok;
}

static bool DecodeOgg(const char* path, s16** outSamples, u32* outFrames, u16* outChannels)
{
    u64 fileSize = FileSize(path);
    if (fileSize == 0) { AX_WARN("audio ogg empty %s", path); return false; }

    bool ok = false;
    u8* file = (u8*)ReadAllFileAlloc(path);
    stb_vorbis_alloc alloc = { (char*)AllocTLSF(AUDIO_VORBIS_ALLOC_SIZE), AUDIO_VORBIS_ALLOC_SIZE };
    int error = 0;
    stb_vorbis* vorbis = stb_vorbis_open_memory(file, (int)fileSize, &error, &alloc);
    if (vorbis)
    {
        stb_vorbis_info info = stb_vorbis_get_info(vorbis);
        u32 frames = stb_vorbis_stream_length_in_samples(vorbis);
        if (frames > 0 && frames < info.sample_rate * AUDIO_MAX_BAKE_SECONDS)
        {
            s32 channels = Mins32(info.channels, 2);
            s16* pcm = AllocTLSFArray(s16, (u64)frames * channels);
            s32 decoded = stb_vorbis_get_samples_short_interleaved(vorbis, channels, pcm, (s32)(frames * channels));
            SDL_AudioSpec spec = { SDL_AUDIO_S16, channels, (s32)info.sample_rate };
            ok = ConvertToEngineFormat(&spec, (const u8*)pcm, decoded * channels * (s32)sizeof(s16), outSamples, outFrames, outChannels);
            DeAllocTLSF(pcm);
        }
        else AX_WARN("audio ogg length invalid %s", path);
        stb_vorbis_close(vorbis);
    }
    else AX_WARN("audio ogg open failed %s error: %i", path, error);

    DeAllocTLSF(alloc.alloc_buffer);
    FreeAllText((char*)file);
    return ok;
}

static void* Mp3Malloc(size_t size, void* user)             { (void)user; return AllocTLSF(size); }
static void* Mp3Realloc(void* p, size_t size, void* user)   { (void)user; return ReAllocTLSF(p, size); }
static void  Mp3Free(void* p, void* user)                   { (void)user; if (p) DeAllocTLSF(p); }

static bool DecodeMp3(const char* path, s16** outSamples, u32* outFrames, u16* outChannels)
{
    u64 fileSize = FileSize(path);
    if (fileSize == 0) { AX_WARN("audio mp3 empty %s", path); return false; }

    u8* file = (u8*)ReadAllFileAlloc(path);
    drmp3_allocation_callbacks callbacks = { NULL, Mp3Malloc, Mp3Realloc, Mp3Free };
    drmp3_config config = { 0 };
    drmp3_uint64 frames = 0;
    s16* pcm = drmp3_open_memory_and_read_pcm_frames_s16(file, (size_t)fileSize, &config, &frames, &callbacks);
    FreeAllText((char*)file);
    if (!pcm || frames == 0 || config.channels == 0) {
        AX_WARN("audio mp3 decode failed %s", path);
        if (pcm) drmp3_free(pcm, &callbacks);
        return false;
    }

    SDL_AudioSpec spec = { SDL_AUDIO_S16, (s32)config.channels, (s32)config.sampleRate };
    bool ok = ConvertToEngineFormat(&spec, (const u8*)pcm, (s32)(frames * config.channels * sizeof(s16)), outSamples, outFrames, outChannels);
    drmp3_free(pcm, &callbacks);
    return ok;
}

// format from the file magic, extensions lie (wav files renamed to .ogg exist)
static u32 ReadMagic(const char* path)
{
    u32 magic = 0;
    SDL_IOStream* io = SDL_IOFromFile(path, "rb");
    if (!io) return 0;
    SDL_ReadIO(io, &magic, sizeof(magic));
    SDL_CloseIO(io);
    return magic;
}

// mp3 starts with an ID3 tag or directly with a frame sync (11 set bits)
static bool IsMp3Magic(u32 magic)
{
    bool id3  = (magic & 0x00FFFFFFu) == 0x00334449u; // "ID3"
    bool sync = (magic & 0xE0FFu) == 0xE0FFu;
    return id3 || sync;
}

// encodes the source to .qoa next to it. out: encoded file bytes (tlsf), NULL on failure
static u8* BakeClip(const char* source, const char* qoaPath, u32* outSize)
{
    const u32 magicRiff = 0x46464952u; // "RIFF"
    const u32 magicOgg  = 0x5367674Fu; // "OggS"
    u32 magic = ReadMagic(source);
    s16* samples = NULL;
    u32  frames = 0;
    u16  channels = 0;
    bool decoded = false;

    if (magic == magicRiff)       decoded = DecodeWav(source, &samples, &frames, &channels);
    else if (magic == magicOgg)   decoded = DecodeOgg(source, &samples, &frames, &channels);
    else if (IsMp3Magic(magic))   decoded = DecodeMp3(source, &samples, &frames, &channels);
    else AX_WARN("audio unsupported source format %s, use wav, ogg vorbis or mp3", source);

    if (!decoded) return NULL;
    if (frames == 0) { SDL_free(samples); AX_WARN("audio clip has no samples %s", source); return NULL; }

    qoa_desc desc = { .channels = channels, .samplerate = AUDIO_SAMPLE_RATE, .samples = frames };
    u8* encoded = (u8*)qoa_encode(samples, &desc, outSize);
    SDL_free(samples);
    if (!encoded) { AX_WARN("audio qoa encode failed %s", source); return NULL; }

    WriteAllBytes(qoaPath, (const char*)encoded, *outSize);
    AX_LOG("audio baked %s -> %s", source, qoaPath);
    return encoded;
}
#else
static u8* BakeClip(const char* source, const char* qoaPath, u32* outSize)
{
    (void)qoaPath; (void)outSize;
    AX_WARN("audio %s has no baked .qoa and conversion is compiled out (CENGINE_AUDIO_BAKE)", source);
    return NULL;
}
#endif // AX_AUDIO_BAKE

static bool IsSourceNewer(const char* source, const char* baked)
{
    SDL_PathInfo src, dst;
    if (!SDL_GetPathInfo(baked, &dst)) return true;
    if (!SDL_GetPathInfo(source, &src)) return false; // only the baked file shipped
    return src.modify_time > dst.modify_time;
}

static bool SetupClip(AudioClip* clip, u8* data, u32 size)
{
    qoa_desc desc;
    if (!qoa_decode_header(data, (int)size, &desc) || desc.samplerate != AUDIO_SAMPLE_RATE ||
        desc.channels == 0 || desc.channels > 2 || desc.samples == 0)
    {
        AX_WARN("audio invalid qoa, needs 48khz mono or stereo");
        return false;
    }
    clip->data       = data;
    clip->size       = size;
    clip->numSamples = desc.samples;
    clip->channels   = (u16)desc.channels;
    clip->frameBytes = qoa_max_frame_size(&desc);
    clip->loaded     = 1;
    return true;
}

u32 AudioClip_Load(const char* path)
{
    u32 hash = StringToHash(path, 0x5bd1e995u);
    for (u32 i = 0; i < g_AudioNumClips; i++)
        if (g_AudioClips[i].pathHash == hash) return i;

    if (g_AudioNumClips >= AUDIO_MAX_CLIPS) {
        AX_WARN("audio clip limit reached %s", path);
        return UINT32_MAX;
    }

    char qoaPath[512];
    s32 len = StringLength(path);
    if (len + 5 >= (s32)sizeof(qoaPath)) { AX_WARN("audio path too long %s", path); return UINT32_MAX; }
    SmallMemCpy(qoaPath, path, len + 1);
    ChangeExtension(qoaPath, len, "qoa");

    u8* data = NULL;
    u32 size = 0;
    bool isQoa = FileHasExtension(path, len, ".qoa");
    if (!isQoa && IsSourceNewer(path, qoaPath))
    {
        data = BakeClip(path, qoaPath, &size);
    }
    if (!data && FileExist(qoaPath)) // a stale bake beats no sound
    {
        size = (u32)FileSize(qoaPath);
        data = (u8*)ReadAllFileAlloc(qoaPath);
    }

    if (!data) { AX_WARN("audio clip missing %s", path); return UINT32_MAX; }

    AudioClip* clip = &g_AudioClips[g_AudioNumClips];
    if (!SetupClip(clip, data, size)) { DeAllocTLSF(data); return UINT32_MAX; }
    clip->pathHash = hash;
    return g_AudioNumClips++;
}

void AudioClip_DestroyAll(void)
{
    for (u32 i = 0; i < g_AudioNumClips; i++)
        DeAllocTLSF(g_AudioClips[i].data);
    MemsetZero(g_AudioClips, sizeof(g_AudioClips));
    g_AudioNumClips = 0;
}

// mixer side decode, kept here so the qoa implementation lives in one file
u32 AudioClip_DecodeFrame(const AudioClip* clip, u32 frameIndex, s16* out)
{
    qoa_desc desc;
    desc.channels   = clip->channels;
    desc.samplerate = AUDIO_SAMPLE_RATE;
    desc.samples    = clip->numSamples;
    u32 offset = 8u + frameIndex * clip->frameBytes;
    if (offset >= clip->size) return 0;
    u32 frameLen = 0;
    qoa_decode_frame(clip->data + offset, clip->size - offset, &desc, out, &frameLen);
    return frameLen;
}
