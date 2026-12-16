"""Deterministic host tests for the persistent GPU pipeline cache (MPC1) and patches."""

from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
RWA_DIR = REPO_ROOT / "malum-metal" / "rwa"
MESA_PATCH = (
    REPO_ROOT / "malum-metal" / "drm-xnu" / "mesa-patches" / "0006-v3d-disk-cache-uncompiled-nir.patch"
)
RWA_PATCH = RWA_DIR / "patches" / "0007-air-persistent-cache.patch"
MANIFEST = RWA_DIR / "manifests" / "26B131-desk.txt"

HARNESS_C = r"""
#include "malum_pipe_cache.h"

#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void write_corrupt_byte(const char *dir, enum malum_pipe_cache_ns ns,
                               const void *key_mat, size_t key_len, int truncate_only) {
    uint8_t key[32];
    char hex[65];
    char path[640];
    malum_pipe_cache_make_key(ns, key_mat, key_len, key);
    malum_pipe_cache_hex(key, hex);
    snprintf(path, sizeof(path), "%s/%.2s/%s.mpc", dir, hex, hex + 2);
    int fd = open(path, O_RDWR);
    assert(fd >= 0);
    if (truncate_only) {
        assert(ftruncate(fd, 40) == 0);
    } else {
        uint8_t b = 0;
        assert(pread(fd, &b, 1, 64) == 1);
        b ^= 0xffu;
        assert(pwrite(fd, &b, 1, 64) == 1);
    }
    close(fd);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    const char *dir = argv[1];

    /* 1. Initialize with explicit dir and tag */
    assert(malum_pipe_cache_init(dir, "V3D 7.1.7.0") == 0);
    assert(malum_pipe_cache_enabled() == 1);

    uint8_t cid_a[32], cid_b[32];
    memset(cid_a, 0x11, sizeof(cid_a));
    memset(cid_b, 0x22, sizeof(cid_b));
    malum_pipe_cache_set_compiler_id(cid_a);

    const char *shader_key = "fixed_frag_lph_cpf:bc=deadbeef:fc=0=01";
    const char *payload = "serialized-nir-and-air-shader-info-payload-0123456789";
    size_t plen = strlen(payload);

    /* 2. Cold miss -> store -> warm hit round-trip */
    void *out = NULL;
    size_t out_len = 0;
    assert(malum_pipe_cache_get(MPC_NS_AIR_NIR, shader_key, strlen(shader_key), &out, &out_len) == 0);
    assert(out == NULL && out_len == 0);

    assert(malum_pipe_cache_put(MPC_NS_AIR_NIR, shader_key, strlen(shader_key), payload, plen) == 0);
    assert(malum_pipe_cache_get(MPC_NS_AIR_NIR, shader_key, strlen(shader_key), &out, &out_len) == 1);
    assert(out != NULL && out_len == plen && memcmp(out, payload, plen) == 0);
    free(out);

    /* 3. Namespace isolation: same key bytes in MPC_NS_TEX_DECL must miss */
    assert(malum_pipe_cache_get(MPC_NS_TEX_DECL, shader_key, strlen(shader_key), &out, &out_len) == 0);
    const char *tex_payload = "tex-decl-table";
    assert(malum_pipe_cache_put(MPC_NS_TEX_DECL, shader_key, strlen(shader_key),
                                tex_payload, strlen(tex_payload)) == 0);
    assert(malum_pipe_cache_get(MPC_NS_TEX_DECL, shader_key, strlen(shader_key), &out, &out_len) == 1);
    assert(out_len == strlen(tex_payload) && memcmp(out, tex_payload, out_len) == 0);
    free(out);

    /* 4. Shader hash mutation (1-bit change) must miss */
    char mutated_key[128];
    snprintf(mutated_key, sizeof(mutated_key), "%s", shader_key);
    mutated_key[strlen(mutated_key) - 1] ^= 0x01;
    assert(malum_pipe_cache_get(MPC_NS_AIR_NIR, mutated_key, strlen(mutated_key), &out, &out_len) == 0);

    /* 5. Compiler version / build-ID change must invalidate (miss) */
    malum_pipe_cache_set_compiler_id(cid_b);
    assert(malum_pipe_cache_get(MPC_NS_AIR_NIR, shader_key, strlen(shader_key), &out, &out_len) == 0);
    malum_pipe_cache_set_compiler_id(cid_a);
    assert(malum_pipe_cache_get(MPC_NS_AIR_NIR, shader_key, strlen(shader_key), &out, &out_len) == 1);
    free(out);

    /* 6. Payload bit-flip corruption is detected, treated as miss, and unlinked */
    write_corrupt_byte(dir, MPC_NS_AIR_NIR, shader_key, strlen(shader_key), 0);
    assert(malum_pipe_cache_get(MPC_NS_AIR_NIR, shader_key, strlen(shader_key), &out, &out_len) == 0);

    /* 7. Truncated file corruption is detected and evicted */
    assert(malum_pipe_cache_put(MPC_NS_AIR_NIR, shader_key, strlen(shader_key), payload, plen) == 0);
    write_corrupt_byte(dir, MPC_NS_AIR_NIR, shader_key, strlen(shader_key), 1);
    assert(malum_pipe_cache_get(MPC_NS_AIR_NIR, shader_key, strlen(shader_key), &out, &out_len) == 0);

    struct malum_pipe_cache_stats st;
    malum_pipe_cache_get_stats(&st);
    assert(st.hits[MPC_NS_AIR_NIR] == 2);
    assert(st.stores[MPC_NS_AIR_NIR] == 2);
    assert(st.corrupt_evicts[MPC_NS_AIR_NIR] == 2);
    assert(st.hits[MPC_NS_TEX_DECL] == 1);
    assert(st.stores[MPC_NS_TEX_DECL] == 1);

    /* 8. MALUM_PIPELINE_CACHE_DISABLE=1 disables reads and writes */
    setenv("MALUM_PIPELINE_CACHE_DISABLE", "1", 1);
    assert(malum_pipe_cache_init(dir, "V3D 7.1.7.0") == 0);
    assert(malum_pipe_cache_enabled() == 0);
    assert(malum_pipe_cache_put(MPC_NS_AIR_NIR, shader_key, strlen(shader_key), payload, plen) == -1);
    assert(malum_pipe_cache_get(MPC_NS_AIR_NIR, shader_key, strlen(shader_key), &out, &out_len) == 0);

    printf("ALL_PIPE_CACHE_TESTS_PASSED\n");
    return 0;
}
"""


class PipelineCacheTests(unittest.TestCase):
    def test_c_cache_engine_roundtrip_invalidation_and_corruption(self) -> None:
        cc = shutil.which("clang") or shutil.which("cc")
        self.assertIsNotNone(cc, "C compiler required for pipeline cache unit test")
        with tempfile.TemporaryDirectory(prefix="malum-pipe-cache-test-") as td:
            td_path = Path(td)
            harness = td_path / "harness.c"
            binary = td_path / "harness"
            cache_dir = td_path / "cache"
            harness.write_text(HARNESS_C, encoding="utf-8")

            cmd = [
                cc,
                "-std=gnu11",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                f"-I{RWA_DIR}",
                str(harness),
                str(RWA_DIR / "malum_pipe_cache.c"),
                "-pthread",
                "-o",
                str(binary),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, f"compile failed: {res.stderr}")

            env = dict(os.environ)
            env.pop("MALUM_PIPELINE_CACHE_DISABLE", None)
            env.pop("MALUM_PIPELINE_CACHE_DIR", None)
            run = subprocess.run([str(binary), str(cache_dir)], env=env, capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, f"harness failed: {run.stdout} | {run.stderr}")
            self.assertIn("ALL_PIPE_CACHE_TESTS_PASSED", run.stdout)

    def test_patches_and_manifest_hygiene(self) -> None:
        self.assertTrue(MESA_PATCH.is_file(), f"missing {MESA_PATCH}")
        self.assertTrue(RWA_PATCH.is_file(), f"missing {RWA_PATCH}")
        mesa_txt = MESA_PATCH.read_text(encoding="utf-8")
        self.assertIn("v3d_uncompiled_nir_v1", mesa_txt)
        self.assertIn("disk_cache_get", mesa_txt)
        self.assertIn("disk_cache_put", mesa_txt)

        rwa_txt = RWA_PATCH.read_text(encoding="utf-8")
        self.assertIn("malum_pipe_cache.h", rwa_txt)
        self.assertIn("MPC_NS_AIR_NIR", rwa_txt)
        self.assertIn("TRANSLATION_CACHE 256", rwa_txt)
        self.assertIn("air_to_nir_kept", rwa_txt)

        self.assertTrue(MANIFEST.is_file(), f"missing {MANIFEST}")
        for idx, line in enumerate(MANIFEST.read_text(encoding="utf-8").splitlines(), start=1):
            self.assertEqual(
                line,
                line.rstrip(" 	"),
                f"{MANIFEST.name}:{idx} has trailing whitespace",
            )


if __name__ == "__main__":
    unittest.main()
