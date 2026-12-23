// render settings window: quality preset, feature toggles and per-effect sections
#include "Include/UIRenderer.h"
#include "Include/UIWindow.h"
#include "Include/Random.h"
#include "Include/Rendering.h"
#include "Include/Terrain.h"
#include "Include/Algorithm.h"
#include "Include/RenderDoc.h"
#include "../EditorInternal.h"

// graphics editor collapsing sections, index into gGraphicsWindow.SectionOpen
enum {
    GraphicsSection_Features,
    GraphicsSection_Sun,
    GraphicsSection_Lights,
    GraphicsSection_Weather,
    GraphicsSection_Shadows,
    GraphicsSection_AO,
    GraphicsSection_SSR,
    GraphicsSection_Post,
    GraphicsSection_DOF,
    GraphicsSection_Fog,
    GraphicsSection_Count
};
typedef struct GraphicsWindow_
{
    u32  QualityIndex;
    bool SectionOpen[GraphicsSection_Count];
} GraphicsWindow;

static GraphicsWindow gGraphicsWindow = {
#ifdef IS_MOBILE
    .QualityIndex = 0u, // Main applies the Low preset on mobile
#else
    .QualityIndex = 2u, // the startup defaults are High with msaa off
#endif
    .SectionOpen  = { [GraphicsSection_Features] = true },
};

static bool GraphicsSectionHeader(Clay_ElementId id, const char* label, u32 section)
{
    gGraphicsWindow.SectionOpen[section] ^= UICollapsingHeader(id, UIStr(label), gGraphicsWindow.SectionOpen[section]);
    return gGraphicsWindow.SectionOpen[section];
}

void DrawGraphicsWindow(bool* open)
{
    RenderSettings* settings = &g_RenderSettings;

    Clay_ElementId windowID = (Clay_ElementId) { .id = StringToHash("Graphics Editor", 5381u) };
    if (UIBeginWindowId(windowID,"Graphics Editor", (float2){ 18.0f, 18.0f }, (float2){ 500.0f, 760.0f }, open, 0u))
    {
        //UISpacing(CLAY_ID("GraphicsEditorDivider0"), 6.0f);
        // reserve the buttons row (38) plus the content child gap (12)
        CLAY(CLAY_ID("GraphicsEditorScroll"), UIScrollPanelDeclaration(UIWindowRemainingHeight(windowID, CLAY_ID("GraphicsEditorScroll"), 50.0f), 12u)) {
            
            if (GraphicsSectionHeader(CLAY_ID("GraphicsEditorFeatureHeader"), "Features", GraphicsSection_Features)) {
                static const char* qualityOptions[] = { "Low", "Medium", "High", "Ultra" };
                if (UIDropdown("Quality", qualityOptions, 4u, &gGraphicsWindow.QualityIndex))
                    ApplyQualityPreset(gGraphicsWindow.QualityIndex);
                UICheckbox("Hi-Z occlusion culling", &settings->enableOcclusion);
                UICheckbox("Ambient occlusion", &settings->enableAO);
                UICheckbox("Contact shadows", &settings->enableContactShadows);
                UICheckbox("Screen space reflections", &settings->enableSSR);
                UICheckbox("Anti-aliasing (MLAA)", &settings->enableMLAA);
                UICheckbox("Bloom", &settings->enableBloom);
                UICheckbox("Soft particles", &settings->enableSoftParticles);
                static const char* msaaOptions[] = { "Off", "2x", "4x", "8x" }; 
                u32 msaaIndex = TrailingZeroCount32(settings->msaaSamples);
                if (UIDropdown("MSAA", msaaOptions, 4u, &msaaIndex))
                {
                    settings->msaaSamples = 1 << msaaIndex;
                }
                static const char* vsyncOptions[VSync_Count] = { "On", "Half rate", "Off" };
                UIDropdown("VSync", vsyncOptions, VSync_Count, &settings->vsyncMode);
                UICheckbox("Show MLAA edge mask", &settings->showMLAAEdges);
                UISliderFloatValue("LOD distance", &settings->lodDistanceModifier, 0.05f, 16.0f, 2);
                UISliderFloatValue("Terrain view distance", &settings->terrainDrawDistance, TERRAIN_DRAW_DISTANCE_MIN, TERRAIN_DRAW_DISTANCE_MAX, 0);
                UISliderFloatValue("Terrain LOD distance", &settings->terrainLodDistance, 0.05f, 16.0f, 2);
                UICheckbox("Terrain wireframe (hides grass)", &settings->terrainWireframe);
                // scene resolution multiplier, the ui stays at native resolution
                UIEditFloat("Render scale", &settings->renderScale, 0.25f, 2.0f, 0.25, 3);
            }
            if (GraphicsSectionHeader(CLAY_ID("GraphicsEditorSunHeader"), "Sun", GraphicsSection_Sun)) {
                UISliderFloatValue("Yaw"  , &settings->sunYaw  , -180.0f, 180.0f, 1);
                UISliderFloatValue("Pitch", &settings->sunPitch, -10.0f, 89.0f, 1);
                UICheckbox("Time of day", &settings->enableTimeOfDay);
                if (settings->enableTimeOfDay)
                {
                    UISliderFloatValue("Hour", &settings->timeOfDay, 0.0f, 24.0f, 2);
                    UISliderFloatValue("Day length (s)", &settings->dayLengthSeconds, 0.0f, 1200.0f, 0);
                }
#ifndef IS_MOBILE
                UICheckbox("Sky lighting (IBL, probes)", &settings->enableSkyLighting);
#endif
                UICheckbox("Night ambient", &settings->enableNightAmbient);
                UISliderFloatValue("Night ambient intensity", &settings->nightAmbientIntensity, 0.0f, 0.5f, 3);
                UISliderFloatValue("Sky diffuse" , &settings->skyDiffuseIntensity , 0.0f, 2.0f, 2);
                UISliderFloatValue("Sky specular", &settings->skySpecularIntensity, 0.0f, 2.0f, 2);
                UICheckbox("Terrain probes", &settings->enableTerrainProbes);
                UISliderFloatValue("Terrain probe spacing", &settings->terrainProbeSpacing, 8.0f, 64.0f, 0);
            }
            if (GraphicsSectionHeader(CLAY_ID("GraphicsEditorLightHeader"), "Lights", GraphicsSection_Lights)) {
                RenderLightDebugInfo lightInfo = RendererGetLightDebugInfo();
                UICheckbox("Local lights", &settings->enableLocalLights);
                UICheckbox("Light frustum culling", &settings->enableLightFrustumCulling);
                UICheckbox("Light occlusion culling", &settings->enableLightOcclusionCulling);
                UICheckbox("Show light rects", &settings->showLightRects);
                UITextU32("Total lights", lightInfo.totalLights);
                UITextU32("Submitted lights", lightInfo.submittedLights);
                UITextU32("Max lights", lightInfo.maxLights);
                UIEditInt("Point shadow maps", &settings->maxVisiblePointShadows, 0, POINT_SHADOW_MAX_LIGHTS);
                UIEditInt("Spot shadow maps", &settings->maxVisibleSpotShadows, 0, SPOT_SHADOW_MAX_LIGHTS);
            }
            if (GraphicsSectionHeader(CLAY_ID("GraphicsEditorWeatherHeader"), "Weather", GraphicsSection_Weather)) {
                UICheckbox("Weather cycle", &settings->enableWeather);
                if (settings->enableWeather)
                    UISliderFloatValue("State length (s)", &settings->weatherSeconds, 10.0f, 600.0f, 0);
                UISliderFloatValue("Cloud coverage", &settings->cloudCoverage, 0.0f, 1.0f, 2);
                UISliderFloatValue("Fogginess"     , &settings->fogginess    , 0.0f, 1.0f, 2);
            }
            if (GraphicsSectionHeader(CLAY_ID("GraphicsEditorShadowHeader"), "Shadows", GraphicsSection_Shadows)) {
                UISliderFloatValue("Max distance"   , &settings->shadowMaxDistance      , 25.0f, 1000.0f, 1);
                UICheckbox("Distant shadows", &settings->enableDistantShadows);
                UISliderFloatValue("Distant range"  , &settings->distantShadowDistance  , 150.0f, 2000.0f, 0);
                UISliderFloatValue("Camera distance", &settings->shadowCameraDistance   , 10.0f,  500.0f, 1);
                UISliderFloatValue("Caster margin"  , &settings->shadowCasterDepthMargin, 10.0f,  500.0f, 1);
                UISliderFloatValue("Cascade overlap", &settings->shadowCascadeOverlap   ,  0.0f,   80.0f, 1);
                UISliderFloatValue("Split near"     , &settings->shadowSplitNearDistance,  1.0f,   80.0f, 1);
                UISliderFloatValue("PSSM lambda"    , &settings->shadowPSSMLambda       ,  0.0f,    1.0f, 2);
                UISliderFloatValue("Contact thickness", &settings->SSSThickness, 0.001f, 0.04f, 3);
                UISliderFloatValue("Contact edge threshold", &settings->SSSBilinearThreshold, 0.001f, 0.2f, 3);
                UISliderFloatValue("Contact contrast", &settings->SSSContrast, 1.0f, 8.0f, 2);
                UISliderFloatValue("Contact intensity", &settings->SSSIntensity, 0.0f, 1.0f, 2);
            }
            if (GraphicsSectionHeader(CLAY_ID("GraphicsEditorAOHeader"), "Ambient occlusion", GraphicsSection_AO)) {
                static const char* aoMethodOptions[AOMethod_Count] = { "HBAO", "GTAO" };
                UIDropdown("Method", aoMethodOptions, AOMethod_Count, &settings->aoMethod);
                if (settings->aoMethod == AOMethod_GTAO)
                {
                    static const char* gtaoQualityOptions[GTAOQuality_Count] = { "Medium", "High", "Ultra" };
                    UIDropdown("GTAO quality", gtaoQualityOptions, GTAOQuality_Count, &settings->gtaoQuality);
                    UISliderFloatValue("GTAO radius" , &settings->gtaoRadius , 0.05f, 5.0f, 2);
                    UISliderFloatValue("GTAO falloff", &settings->gtaoFalloff, 0.05f, 1.0f, 2);
                    UISliderFloatValue("GTAO power"  , &settings->gtaoPower  , 0.25f, 6.0f, 2);
                    UISliderFloatValue("Denoise blur", &settings->gtaoDenoiseBlurBeta, 0.1f, 4.0f, 2);
                    UIEditInt("Denoise passes", &settings->gtaoDenoisePasses, 1, GTAO_MAX_DENOISE_PASSES);
                }
                else
                {
                    UISliderFloatValue("Radius"   , &settings->hbaoRadius   , 0.05f, 5.0f, 2);
                    UISliderFloatValue("Bias"     , &settings->hbaoBias     ,  0.0f, 1.0f, 2);
                    UISliderFloatValueId("Intensity", 0, &settings->hbaoIntensity, 0.0f, 6.0f, 2);
                    UISliderFloatValue("Power"    , &settings->hbaoPower    , 0.25f, 6.0f, 2);
                    UIEditInt("Directions", &settings->hbaoDirections, 2, 16);
                }
            }
            if (GraphicsSectionHeader(CLAY_ID("GraphicsEditorSSRHeader"), "Reflections", GraphicsSection_SSR)) {
                UISliderFloatValue("Max distance", &settings->ssrMaxDistance, 1.0f, 200.0f, 1);
                UISliderFloatValue("Thickness"   , &settings->ssrThickness  , 0.005f, 0.5f, 3);
                UISliderFloatValueId("Intensity", 1, &settings->ssrIntensity, 0.0f, 2.0f, 2);
                SSRDemoUI();
            }
            if (GraphicsSectionHeader(CLAY_ID("GraphicsEditorPostHeader"), "Post / AA", GraphicsSection_Post)) {
                UISliderFloatValue("MLAA threshold", &settings->mlaaThreshold  , 0.01f, 0.25f, 3);
                UISliderFloatValue("Bloom threshold", &settings->bloomThreshold, 0.00f, 8.00f, 2);
                UISliderFloatValue("Bloom knee"     , &settings->bloomKnee     , 0.01f, 4.00f, 2);
                UISliderFloatValue("Bloom clamp"    , &settings->bloomClamp    , 1.00f, 128.0f, 1);
                UISliderFloatValue("Bloom intensity", &settings->bloomIntensity, 0.00f, 1.00f, 3);
                UICheckbox("Auto exposure", &settings->enableAutoExposure);
                UISliderFloatValue("Exposure"      , &settings->exposure       , 0.10f, 4.00f, 2);
                if (settings->enableAutoExposure)
                {
                    UISliderFloatValue("Auto exposure key"  , &settings->autoExposureKey  , 0.02f, 1.00f, 2);
                    UISliderFloatValue("Auto exposure speed", &settings->autoExposureSpeed, 0.10f, 10.0f, 2);
                    UISliderFloatValue("Auto exposure min"  , &settings->autoExposureMin  , 0.01f, 1.00f, 2);
                    UISliderFloatValue("Auto exposure max"  , &settings->autoExposureMax  , 1.00f, 32.0f, 1);
                }
                UISliderFloatValue("Gamma"         , &settings->gamma          , 1.00f, 3.20f, 2);
                UISliderFloatValue("God rays"      , &settings->godRayIntensity, 0.00f, 8.00f, 2);
                UIEditInt("God ray samples", &settings->godRaySamples, 0, 128);
                UICheckbox("Chromatic aberration", &settings->enableChromaticAberration);
                if (settings->enableChromaticAberration)
                    UISliderFloatValue("Aberration (px)", &settings->chromaticAberration, 0.00f, 32.00f, 2);
            }
            if (GraphicsSectionHeader(CLAY_ID("GraphicsEditorDOFHeader"), "Depth of field", GraphicsSection_DOF)) {
                UICheckbox("Enable depth of field", &settings->enableDOF);
                if (settings->enableDOF)
                {
                    UICheckbox("Auto focus", &settings->dofAutoFocus);
                    if (settings->dofAutoFocus)
                        UISliderFloatValue("Focus speed", &settings->dofFocusSpeed, 0.10f, 20.0f, 1);
                    else
                        UISliderFloatValue("Focus distance", &settings->dofFocusDistance, 0.10f, 200.0f, 2);
                    UISliderFloatValue("Focal length (mm)", &settings->dofFocalLength, 12.0f, 300.0f, 0);
                    UISliderFloatValue("F-stop"           , &settings->dofFStop      , 0.70f, 22.0f, 1);
                    UISliderFloatValue("Max blur radius"  , &settings->dofMaxRadius  , 1.00f, DOF_MAX_RADIUS, 1);
                    static const char* dofQualityOptions[] = { "25 taps", "49 taps" };
                    UIDropdown("Quality", dofQualityOptions, 2u, &settings->dofQuality);
                }
            }
            if (GraphicsSectionHeader(CLAY_ID("GraphicsEditorFogHeader"), "Height fog", GraphicsSection_Fog)) {
                UICheckbox("Enable height fog", &settings->enableHeightFog);
                UISliderFloatValue("Density"    , &settings->fogDensity   , 0.00f,  1.00f, 2);
                UISliderFloatValue("Base height", &settings->fogHeight    , -50.0f, 50.00f, 1);
                UISliderFloatValue("Falloff"    , &settings->fogFalloff   , 0.001f, 0.50f, 3);
                UISliderFloatValue("Sun scatter", &settings->fogSunScatter, 0.00f,  1.00f, 2);
                UIColorEdit3("Color", settings->fogColor);
                UICheckbox("Volumetric (froxel)", &settings->enableVolumetricFog);
                if (settings->enableVolumetricFog)
                {
                    UISliderFloatValue("Anisotropy"    , &settings->volumetricAnisotropy, 0.00f, 0.95f, 2);
                    UISliderFloatValue("Sun shafts"    , &settings->volumetricSunScale  , 0.00f, 4.00f, 2);
                    UISliderFloatValue("Light scatter" , &settings->volumetricLightScale, 0.00f, 8.00f, 2);
                    UISliderFloatValue("Noise amount"  , &settings->volumetricNoiseAmount, 0.00f, 1.00f, 2);
                    UISliderFloatValue("Noise size"    , &settings->volumetricNoiseSize  , 0.50f, 50.0f, 1);
                    UISliderFloatValue("Noise speed"   , &settings->volumetricNoiseSpeed , 0.00f, 10.0f, 1);
                }
            }
        }
        CLAY(CLAY_ID("GraphicsEditorButtons"), {
            .layout = {
                .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(38.0f) },
                .childGap = 10,
                .layoutDirection = CLAY_LEFT_TO_RIGHT
            }
        }) {
            if (UIButton("Reset", (Clay_Dimensions){ 100.0f, 34.0f }, false))
            {
                gGraphicsWindow.QualityIndex = 2u;
                *settings = RenderSettingsDefaults();
            }
#ifndef IS_WEB
            if (RenderDocAvailable())
            {
                if (UIButton("RenderDoc Capture", (Clay_Dimensions){ 170.0f, 34.0f }, false)) RenderDocCaptureFrame();
            }
            else if (UIButton("Restart with RenderDoc", (Clay_Dimensions){ 210.0f, 34.0f }, false)) RenderDocRelaunch();
#endif
        }
        UIEndWindow();
    }
}
