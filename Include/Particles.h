#ifndef CP_PARTICLES
#define CP_PARTICLES

#include <SDL3/SDL_gpu.h>
#include "Math/Vector.h"

// gpu simulated particles. emitters are queued on the cpu and spawned, integrated and
// compacted in compute, drawn as camera facing billboards with one indirect draw.
// the pool is a ring of PARTICLE_MAX, when it wraps the oldest particles are replaced.

#define PARTICLE_FLAG_ADDITIVE 1u // adds light instead of blending, for sparks and fire
#define PARTICLE_FLAG_COLLIDE  2u // bounces off the opaque depth buffer, only on screen surfaces within about half a meter
#define PARTICLE_FLAG_STRETCH  4u // billboard stretches along its velocity, see ParticleEmitter.stretch

// texture ids, 255 is the failure value. the first ids are generated defaults, masks multiply the particle alpha
#define PARTICLE_TEXTURE_INVALID 255u
typedef enum ParticleTexture_
{
    ParticleTex_CircleSoft,     // smooth falloff disc, the default
    ParticleTex_CircleHard,     // disc with a thin soft edge
    ParticleTex_Ring,           // thin ring
    ParticleTex_RingThick,
    ParticleTex_CircleFadeIn,   // transparent center fading in toward a soft rim, shockwaves
    ParticleTex_RadialGradient, // linear 1 at the center, 0 at the rim
    ParticleTex_GradientX,      // 0 left, 1 right
    ParticleTex_GradientY,      // 0 top, 1 bottom
    ParticleTex_FadeEdges,      // soft square
    ParticleTex_Streak,         // thin horizontal soft ellipse, motion streaks and sparks
    ParticleTex_Star4,
    ParticleTex_Star5,
    ParticleTex_Sparkle,        // glint with cross shaped spikes
    ParticleTex_Puff,           // noisy cloud blob for smoke and fire
    ParticleTex_Square,
    ParticleTex_Dissolve,       // flipbook: PARTICLE_DISSOLVE_FRAMES consecutive ids, a puff eroding into nothing
    ParticleTex_DefaultCount = ParticleTex_Dissolve + 16
} ParticleTexture;
#define PARTICLE_DISSOLVE_FRAMES 16u

typedef struct ParticleEmitter_
{
    float3 position;
    float3 direction;    // cone axis
    u32    count;
    f32    coneAngle;    // half angle in radians, PI sprays in every direction
    f32    speedMin, speedMax;
    f32    lifeMin, lifeMax;
    f32    sizeStart, sizeEnd;
    f32    sizeJitter;   // 0 - 1 random size scale
    f32    radius;       // spawn sphere
    f32    colorStart[4]; // linear rgba, tweened over the life of the particle
    f32    colorEnd[4];
    f32    gravity;      // multiplier of 9.81 m/s^2
    f32    drag;         // 1/s
    f32    emissive;     // rgb multiplier, above 1 blooms
    f32    spin;         // max rad/s
    u8     texture;      // atlas id from Particles_AddTexture, ParticleTexture for the defaults. first frame of a flipbook
    u8     frames;       // flipbook frame count, ids texture .. texture + frames - 1. 0 or 1 is a still texture
    f32    flipbookCycles; // flipbook plays this many times over the life of a particle, 1 plays once
    f32    friction;     // 0 - 1 sideways speed kept on every PARTICLE_FLAG_COLLIDE contact, 1 slides forever
    f32    stretch;      // PARTICLE_FLAG_STRETCH: extra length in meters per m/s of speed, replaces spin. the mask's x axis
                         // lies along the velocity, so streak masks work best
    f32    bounce;       // 0 - 1 restitution of PARTICLE_FLAG_COLLIDE, 0 sticks and slides
    u32    flags;
} ParticleEmitter;

// puffs of white smoke going up
ParticleEmitter ParticleEmitterDefault(void);

// packs a width * height single channel mask (row major, 1 byte per pixel) into the shared atlas.
// at most PARTICLE_MAX_TEXTURES, sizes up to half the atlas. out: id, PARTICLE_TEXTURE_INVALID when full or invalid
u8 Particles_AddTexture(const u8* bytes, u32 width, u32 height);

// packs a sheet of columns x rows equal frames (row major, left to right) as consecutive textures.
// out: id of the first frame, set ParticleEmitter.texture to it and .frames to columns * rows
u8 Particles_AddFlipbook(const u8* sheet, u32 sheetWidth, u32 sheetHeight, u32 columns, u32 rows);
u8 Particles_AddFlipbookFromPath(const char* path, u32 columns, u32 rows);

// loads an image file as a mask: the alpha channel when the image has transparency, else its luminance
u8 Particles_AddTextureFromPath(const char* path);

// atlas inspection for the editor. out: false for an id that was never added
u32  Particles_TextureCount(void);
bool Particles_GetTextureRect(u8 id, u32* x, u32* y, u32* width, u32* height);
// percent of the atlas area taken by packed textures including gutters
f32  Particles_AtlasUsage(void);

// soft particles: quads fade out over (half their size * scale) as they approach opaque geometry. 0 = hard edges
void Particles_SetSoftness(f32 scale);
f32  Particles_GetSoftness(void);
// PARTICLE_ATLAS_SIZE / 2 square grayscale rgba8 view of the atlas, the selected texture outlined in red
// (PARTICLE_TEXTURE_INVALID for none). refreshed when the atlas or the selection changed, NULL without a gpu
SDL_GPUTexture* Particles_AtlasPreview(u8 selected);

// queues count particles for the next frame, dropped with a warning when the frame budget is full
void Particles_Emit(const ParticleEmitter* emitter);

// particles alive are not counted on the cpu, this is how many were queued since start
u64  Particles_TotalEmitted(void);

// gpu round trip check for the self test: emits, simulates on the gpu, reads the pool back and
// logs what it finds. out: false when any check failed
bool Particles_SelfTest(void);

#endif // CP_PARTICLES
