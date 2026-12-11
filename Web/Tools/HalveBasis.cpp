// Web build helper: writes a half resolution copy of .basis textures, keeping their encoding.
// Each image's level 0 is transcoded to RGBA, box filtered to half size and encoded again with the
// file's own format (ETC1S/UASTC), color space, alpha, array type and mip chain length (one level less).
//
// usage: HalveBasis <list.txt>    every line: <input.basis>|<output.basis>
// built and run by Web/BuildWeb.py against Extern/basis_universal
#include "encoder/basisu_comp.h"
#include "encoder/basisu_enc.h"
#include "transcoder/basisu_transcoder.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace basisu;

static bool ReadFile(const char* path, std::vector<uint8_t>& out)
{
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    out.resize((size_t)size);
    bool ok = size > 0 && fread(out.data(), 1, (size_t)size, f) == (size_t)size;
    fclose(f);
    return ok;
}

static bool ContainsNoCase(const char* text, const char* word)
{
    std::string a(text), b(word);
    for (char& c : a) c = (char)tolower((unsigned char)c);
    for (char& c : b) c = (char)tolower((unsigned char)c);
    return a.find(b) != std::string::npos;
}

static image HalveImage(const image& src)
{
    uint32_t w = src.get_width() > 1 ? src.get_width() / 2 : 1;
    uint32_t h = src.get_height() > 1 ? src.get_height() / 2 : 1;
    image dst(w, h);
    for (uint32_t y = 0; y < h; y++)
    {
        for (uint32_t x = 0; x < w; x++)
        {
            uint32_t sx = minimum(x * 2, src.get_width() - 1), sx1 = minimum(sx + 1, src.get_width() - 1);
            uint32_t sy = minimum(y * 2, src.get_height() - 1), sy1 = minimum(sy + 1, src.get_height() - 1);
            const color_rgba* p[4] = { &src(sx, sy), &src(sx1, sy), &src(sx, sy1), &src(sx1, sy1) };
            color_rgba& o = dst(x, y);
            for (int c = 0; c < 4; c++)
                o[c] = (uint8_t)(((uint32_t)(*p[0])[c] + (*p[1])[c] + (*p[2])[c] + (*p[3])[c] + 2u) / 4u);
        }
    }
    return dst;
}

static bool HalveFile(const char* inPath, const char* outPath, job_pool& pool)
{
    std::vector<uint8_t> data;
    if (!ReadFile(inPath, data)) { printf("HalveBasis: cannot read %s\n", inPath); return false; }

    basist::basisu_transcoder transcoder;
    basist::basisu_file_info info;
    if (!transcoder.get_file_info(data.data(), (uint32_t)data.size(), info) || !transcoder.start_transcoding(data.data(), (uint32_t)data.size()))
    {
        printf("HalveBasis: not a basis file %s\n", inPath);
        return false;
    }

    basis_compressor_params params;
    params.m_out_filename = outPath;
    params.m_write_output_basis_or_ktx2_files = true;
    params.m_create_ktx2_file = false;
    params.m_tex_type = info.m_tex_type;
    params.m_userdata0 = info.m_userdata0;
    params.m_userdata1 = info.m_userdata1;

    uint32_t levels = 1;
    for (uint32_t i = 0; i < info.m_total_images; i++)
    {
        basist::basisu_image_info imageInfo;
        transcoder.get_image_info(data.data(), (uint32_t)data.size(), imageInfo, i);
        levels = maximum(levels, info.m_image_mipmap_levels[i]);

        image full(imageInfo.m_orig_width, imageInfo.m_orig_height);
        if (!transcoder.transcode_image_level(data.data(), (uint32_t)data.size(), i, 0, full.get_ptr(),
                                              imageInfo.m_orig_width * imageInfo.m_orig_height,
                                              basist::transcoder_texture_format::cTFRGBA32, 0,
                                              imageInfo.m_orig_width, nullptr, imageInfo.m_orig_height))
        {
            printf("HalveBasis: transcode failed %s image %u\n", inPath, i);
            return false;
        }
        params.m_source_images.push_back(HalveImage(full));
    }

    const bool linear = !info.m_srgb;
    params.m_perceptual = !linear;
    params.m_ktx2_and_basis_srgb_transfer_function = !linear;
    params.m_mip_srgb = !linear;
    params.m_renormalize = linear && ContainsNoCase(inPath, "normal");
    params.m_y_flip = false; // the transcoded pixels are already in the stored orientation

    // one level less than the source chain: the smallest mip keeps its size
    if (levels > 1)
    {
        const image& first = params.m_source_images[0];
        params.m_mip_gen = true;
        params.m_mip_smallest_dimension = (int)maximum(1u, maximum(first.get_width(), first.get_height()) >> (levels - 2));
        params.m_mip_filter = "kaiser";
        params.m_mip_wrapping = true;
        params.m_mip_fast = false;
    }

    if (info.m_etc1s)
    {
        params.set_format_mode(basist::basis_tex_format::cETC1S);
        params.m_quality_level = BASISU_DEFAULT_QUALITY;
        params.m_etc1s_compression_level = 2;
        params.m_force_alpha = info.m_has_alpha_slices;
    }
    else
    {
        params.set_format_mode(basist::basis_tex_format::cUASTC_LDR_4x4);
        params.m_pack_uastc_ldr_4x4_flags = cPackUASTCLevelDefault;
        params.m_rdo_uastc_ldr_4x4 = false;
    }

    params.m_multithreading = true;
    params.m_pJob_pool = &pool;
    params.m_status_output = false;
    params.m_print_stats = false;

    basis_compressor compressor;
    if (!compressor.init(params) || compressor.process() != basis_compressor::cECSuccess)
    {
        printf("HalveBasis: encode failed %s\n", inPath);
        return false;
    }
    return true;
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: HalveBasis <list.txt>  (lines: input.basis|output.basis)\n"); return 1; }
    basisu_encoder_init();
    job_pool pool(std::thread::hardware_concurrency());

    FILE* list = fopen(argv[1], "rb");
    if (!list) { printf("HalveBasis: cannot open %s\n", argv[1]); return 1; }
    int failures = 0, done = 0;
    char line[2048];
    while (fgets(line, sizeof(line), list))
    {
        line[strcspn(line, "\r\n")] = 0;
        char* split = strchr(line, '|');
        if (!split) continue;
        *split = 0;
        if (HalveFile(line, split + 1, pool)) done++;
        else failures++;
        printf("HalveBasis: %d done, %d failed\n", done, failures);
        fflush(stdout);
    }
    fclose(list);
    return failures ? 2 : 0;
}
