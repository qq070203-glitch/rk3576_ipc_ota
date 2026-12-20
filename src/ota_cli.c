#define _GNU_SOURCE
#include "ota_manager.h"
#include "sha256.h"

#include <stdio.h>
#include <string.h>

int main(int argc, char** argv) {
    if (argc < 2) {
        printf("Usage:\n");
        printf("  %s init  --ota-root dir --state-dir dir [--ver-a v] [--ver-b v]\n", argv[0]);
        printf("  %s apply --ota-root dir --state-dir dir --version v --artifact path [--sha256 hex]\n", argv[0]);
        printf("  %s stage --ota-root dir --state-dir dir --version v --artifact path [--sha256 hex]\n", argv[0]);
        printf("  %s sha256 path\n", argv[0]);
        return 0;
    }

    if (strcmp(argv[1], "sha256") == 0 && argc >= 3) {
        char hex[65];
        if (sha256_file_hex(argv[2], hex) != 0) return 1;
        printf("%s\n", hex);
        return 0;
    }

    if (strcmp(argv[1], "init") == 0) {
        const char* ota_root = "./ota_slots";
        const char* state_dir = "./ota_state";
        const char* va = "1.0.0";
        const char* vb = "0.0.0";
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--ota-root") == 0 && i + 1 < argc) ota_root = argv[++i];
            else if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) state_dir = argv[++i];
            else if (strcmp(argv[i], "--ver-a") == 0 && i + 1 < argc) va = argv[++i];
            else if (strcmp(argv[i], "--ver-b") == 0 && i + 1 < argc) vb = argv[++i];
        }
        return ota_state_init(ota_root, state_dir, va, vb) == 0 ? 0 : 1;
    }

    if (strcmp(argv[1], "apply") == 0 || strcmp(argv[1], "stage") == 0) {
        int is_stage = (strcmp(argv[1], "stage") == 0);
        const char* ota_root = "./ota_slots";
        const char* state_dir = "./ota_state";
        const char* ver = NULL;
        const char* art = NULL;
        const char* sha = NULL;
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--ota-root") == 0 && i + 1 < argc) ota_root = argv[++i];
            else if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) state_dir = argv[++i];
            else if (strcmp(argv[i], "--version") == 0 && i + 1 < argc) ver = argv[++i];
            else if (strcmp(argv[i], "--artifact") == 0 && i + 1 < argc) art = argv[++i];
            else if (strcmp(argv[i], "--sha256") == 0 && i + 1 < argc) sha = argv[++i];
        }
        if (!ver) {
            fprintf(stderr, "Missing --version\n");
            return 1;
        }
        int rc = is_stage
                     ? ota_stage_update(ota_root, state_dir, ver, art, sha)
                     : ota_apply_update(ota_root, state_dir, ver, art, sha);
        return rc == 0 ? 0 : 2;
    }

    fprintf(stderr, "Unknown command: %s\n", argv[1]);
    return 1;
}
