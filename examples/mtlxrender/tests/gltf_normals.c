/* Normals of a rotated and unevenly scaled glTF node: each must stay
 * perpendicular to its triangle, on the same side (scene_load_gltf). */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "gltf_load.h"

int main(int argc, char **argv) {
    /* one triangle in the plane x + 2 y + 3 z = 6 with its normal at each corner */
    float d[18] = {6, 0, 0, 0, 3, 0, 0, 0, 2};
    const float l = sqrtf(14.0f);
    for (int k = 0; k < 3; k++) { d[9 + 3 * k] = 1 / l; d[10 + 3 * k] = 2 / l; d[11 + 3 * k] = 3 / l; }
    char path[4096], b64[128];
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const unsigned char *p = (const unsigned char *)d;
    int n = 0;
    for (size_t i = 0; i < sizeof d; i += 3) {
        unsigned v = (unsigned)p[i] << 16 | (unsigned)p[i + 1] << 8 | p[i + 2];
        for (int k = 18; k >= 0; k -= 6) b64[n++] = T[v >> k & 63];
    }
    b64[n] = 0;
    snprintf(path, sizeof path, "%s/gltf_normals.gltf", argc > 1 ? argv[1] : ".");
    FILE *f = fopen(path, "w");
    if (!f) return 1;
    fprintf(f, "{\"asset\":{\"version\":\"2.0\"},\"scene\":0,\"scenes\":[{\"nodes\":[0]}],\"nodes\":[{\"mesh\":0,"
               "\"rotation\":[0.70710678,0,0,0.70710678],\"scale\":[1,2,0.5]}],"
               "\"meshes\":[{\"primitives\":[{\"attributes\":{\"POSITION\":0,\"NORMAL\":1}}]}],"
               "\"buffers\":[{\"byteLength\":72,\"uri\":\"data:application/octet-stream;base64,%s\"}],"
               "\"bufferViews\":[{\"buffer\":0,\"byteOffset\":0,\"byteLength\":36},{\"buffer\":0,\"byteOffset\":36,"
               "\"byteLength\":36}],\"accessors\":[{\"bufferView\":0,\"componentType\":5126,\"count\":3,\"type\":\"VEC3\","
               "\"min\":[0,0,0],\"max\":[6,3,2]},{\"bufferView\":1,\"componentType\":5126,\"count\":3,\"type\":\"VEC3\"}]}\n",
            b64);
    fclose(f);
    Scene s;
    if (scene_load_gltf(path, &s, 0) || s.ntri != 1) { printf("FAIL: cannot load %s\n", path); return 1; }
    const float *v = s.verts;
    double a[3], b[3], g[3], worst = 1.0;
    for (int k = 0; k < 3; k++) { a[k] = v[3 + k] - v[k]; b[k] = v[6 + k] - v[k]; }
    for (int k = 0; k < 3; k++) g[k] = a[(k + 1) % 3] * b[(k + 2) % 3] - a[(k + 2) % 3] * b[(k + 1) % 3];
    for (int c = 0; c < 3; c++) {
        const float *q = s.tri_n + 3 * c;
        double dot = g[0] * q[0] + g[1] * q[1] + g[2] * q[2];
        worst = fmin(worst, dot / sqrt((g[0] * g[0] + g[1] * g[1] + g[2] * g[2]) * (q[0] * q[0] + q[1] * q[1] + q[2] * q[2])));
    }
    scene_free(&s);
    printf("gltf_normals: cosine to the face normal %.7f%s\n", worst, worst > 0.999999 ? "" : "  FAIL");
    return worst > 0.999999 ? 0 : 1;
}
