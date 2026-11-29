// clang GenerateMetallicRoughness.c -O2 -std=c99 -Wall -Wextra -Wpedantic -o MRT.exe
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include <windows.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../Extern/stb/stb_image.h"
#include "../Extern/stb/stb_image_write.h"
#include "../Extern/stb/stb_image_resize2.h"

#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define CLAMP(x, a, b) (MAX((a), ((x) < (b) ? (x) : (b))))
#define LERP(a, b, t) ((a) + ((b) - (a)) * (t))

static float rgb2vibrance(float r, float g, float b)
{
    float p = LERP(b, g, b <= g ? 1.0f : 0.0f);
    float q = LERP(r, p, p <= r ? 1.0f : 0.0f);
    return q * q;
}

static inline bool IsUpper(char a)  { return a >= 'A' && a <= 'Z'; }
static inline char ToLower(char a)  { return IsUpper(a) ? a + ('a' - 'A') : a; }

static inline float EaseOut(float x) { 
    float r = 1.0f - x;
    return 1.0f - (r * r); 
}

static bool StringContains(const char* name, const char* search)
{
    if (!*search) return true;
    int nameLen = strlen(name);
    int searchLen = strlen(search);
    if (searchLen > nameLen) return false;

    char s0Lower = ToLower(*search);
    for (int offset = 0; offset <= nameLen - searchLen; offset++)
    {
        if (ToLower(name[offset]) == s0Lower)
        {
            int i = 1;
            for (; i < searchLen; i++) 
                if (ToLower(name[offset + i]) != ToLower(search[i])) break;

            if (i == searchLen) return true;
        }
    }
    return false;
}
// https://stackoverflow.com/questions/779875/what-function-is-to-replace-a-substring-from-a-string-in-c
// You must free the result if result is non-NULL.
char* StringReplace(const char* orig, char* rep, char* with) {
    const char *ins; // the next insert point
    char *result;  // the return string
    char *tmp;     // varies
    int len_rep;   // length of rep (the string to remove)
    int len_with;  // length of with (the string to replace rep with)
    int len_front; // distance between rep and end of last rep
    int count;     // number of replacements

    if (!orig || !rep)
        return NULL;
    len_rep = strlen(rep);
    if (len_rep == 0)
        return NULL; // empty rep causes infinite loop during count
    if (!with)
        with = "";
    len_with = strlen(with);

    // count the number of replacements needed
    ins = orig;
    for (count = 0; (tmp = strstr(ins, rep)); ++count) {
        ins = tmp + len_rep;
    }

    tmp = result = malloc(strlen(orig) + (len_with - len_rep) * count + 1);
    if (!result)
        return NULL;

    // first time through the loop, all the variable are set correctly from here on,
    //    tmp points to the end of the result string
    //    ins points to the next occurrence of rep in orig
    //    orig points to the remainder of orig after "end of rep"
    while (count--) {
        ins = strstr(orig, rep);
        len_front = ins - orig;
        tmp = strncpy(tmp, orig, len_front) + len_front;
        tmp = strcpy(tmp, with) + len_with;
        orig += len_front + len_rep; // move to next "end of rep"
    }
    strcpy(tmp, orig);
    return result;
}

static int ContainsMRT(const char* name) {
    return StringContains(name, "OcclusionRoughnessMetallic"); // || StringContains(name, "MRT1");
}

static int WriteTexture(const char* path, int w, int h, unsigned char* pixels)
{
    const char* ext = strrchr(path, '.');
    if (!ext) return 0;
    if (!_stricmp(ext, ".png"))
        return stbi_write_png(path, w, h, 4, pixels, w * 4);
    if (!_stricmp(ext, ".jpg") || !_stricmp(ext, ".jpeg"))
        return stbi_write_jpg(path, w, h, 3, pixels, 100);
    if (!_stricmp(ext, ".bmp"))
        return stbi_write_bmp(path, w, h, 4, pixels);
    if (!_stricmp(ext, ".tga"))
        return stbi_write_tga(path, w, h, 4, pixels);
    return 0;
}

static stbi_uc* TryFindTexture(const char* path, const char* replaced, int* width, int* height)
{
    char* changedPath = StringReplace(path, "OcclusionRoughnessMetallic", replaced);
    stbi_uc* texture = stbi_load(changedPath, width, height, NULL, 4);
    free(changedPath);
    return texture;
}

static int ProcessTexture(const char* path, void* data)
{
    (void)data;
    const char* name = strrchr(path, '\\');
    name = name ? name + 1 : path;
    if (!ContainsMRT(name))
        return 0;

    int width, height;
    stbi_uc* metallicRoughnessImage = stbi_load(path, &width, &height, NULL, 4);

    if (!metallicRoughnessImage) {
        printf("Failed to load MRT: %s\n", path);
        return 0;
    }

    size_t pixelCount = (size_t)width * height;
    unsigned char* result = malloc(pixelCount * 4);

    for (size_t i = 0; i < pixelCount; i++)
    {
        // const unsigned char* src = diffuse + i * 4;
        const unsigned char* mr = metallicRoughnessImage + i * 4;
        unsigned char* dst = result + i * 4;
        // float r = src[0] / 255.0f;
        // float g = src[1] / 255.0f;
        // float b = src[2] / 255.0f;
        // 
        // float luminance = r * 0.2126f + g * 0.7152f + b * 0.0722f;
        // float equality = luminance / MAX(MAX(r, g), MAX(b, 0.000001f));
        // float vibrance = rgb2vibrance(r, g, b);

        // float metallicOld = mr[0] / 255.0f;
        // float metallic = LERP(equality, 1.0f - vibrance, 0.5f) * metallicOld;
        // metallic = CLAMP((metallic - 0.2f) * 1.2f, 0.001f, 1.0f);
        // 
        // float roughness = mr[1] / 255.0f;
        // float roughness = LERP(1.0f - luminance, equality, 0.5f);
        // roughness = 1.0f - roughness;
        // roughness = LERP(roughness, 1.0f - metallic, 0.35f);
        // roughness = CLAMP(roughness, 0.0f, 1.0f);
        dst[0] = mr[2];//(unsigned char)(EaseOut(1.0f - metallic) * 255.0f);
        dst[1] = mr[1];// (unsigned char)(roughness * 255.0f);
        dst[2] = mr[0];
        dst[3] = 255;
    }

    int success = WriteTexture(path, width, height, result);
    printf("%s: %s\n", success ? "Updated" : "Failed", path);
    free(result);
    return 0;
}

typedef int (*FolderVisitFn)(const char* path, void* data);

int VisitFolder(const char* root, FolderVisitFn visitFn, void* data, bool recurse)
{
    if (!root || !root[0] || !visitFn)
        return -1;
    char search[4096];
    char path[4096];

    int len = snprintf(search, sizeof(search), "%s%s*",
                       root, (root[strlen(root) - 1] == '\\' || root[strlen(root) - 1] == '/') ? "" : "\\");

    if (len < 0 || len >= sizeof(search))
        return -1;

    WIN32_FIND_DATAA fd;
    HANDLE handle = FindFirstFileA(search, &fd);

    if (handle == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_FILE_NOT_FOUND ? 0 : -1;

    int count = 0;
    int rootLen = (int)strlen(root);

    while (1)
    {
        if (strcmp(fd.cFileName, ".") && strcmp(fd.cFileName, ".."))
        {
            int pathLen = snprintf(path, sizeof(path), "%s%s%s",
                                   root,
                                   (root[rootLen - 1] == '\\' || root[rootLen - 1] == '/') ? "" : "\\",
                                   fd.cFileName);

            if (pathLen < 0 || pathLen >= sizeof(path)) {
                count = -1;
                break;
            }

            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            {
                if (recurse) {
                    int result = VisitFolder(path, visitFn, data, true);
                    if (result < 0) {
                        count = -1;
                        break;
                    }
                    count += result;
                }
            }
            else
            {
                if (visitFn(path, data) != 0) {
                    count = -1;
                    break;
                }

                count++;
            }
        }

        if (!FindNextFileA(handle, &fd))
            break;
    }

    FindClose(handle);
    return count;
}

int main(int argc, char** argv)
{
    if (argc < 2) {
        printf("Usage: MRT.exe <folder>\n");
        return 1;
    }

    int count = VisitFolder(argv[1], ProcessTexture, NULL, true);

    if (count < 0) {
        printf("Folder traversal failed.\n");
        return 1;
    }

    printf("Visited %d files.\n", count);
    return 0;
}