"""Production shadow recorder and shader specialization, using a CPU Vulkan ICD."""
import os
import re
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

TESTS = Path(__file__).resolve().parent


class ShadowInstances(unittest.TestCase):
    def test_recording_commands_seal_pending_draws(self):
        backend = (TESTS.parent / "rsx_vulkan_backend.c").read_text()
        commands = set(re.findall(r"X\((vkCmd\w+|vk(?:Begin|End|Reset)CommandBuffer|vkQueueSubmit)\)", backend))
        covered = set(re.findall(r"#define p(\w+)\(\.\.\.\)\s+\(VK_ORDER_SHADOW\(\)", backend))
        overriding = dict(re.findall(
            r"#define p(vkCmdBind\w+)\([^\n]+\) \\\n"
            r"\s*\(__builtin_expect\(vk_shadow_pending_count != 0, 0\) \? (vk_shadow_before_\w+_bind)", backend))
        self.assertEqual(overriding, {
            "vkCmdBindPipeline": "vk_shadow_before_pipeline_bind",
            "vkCmdBindDescriptorSets": "vk_shadow_before_descriptor_bind",
        })
        covered.update(overriding)
        self.assertTrue(commands)
        self.assertEqual(commands - covered, set())
        # A new raw call site would bypass the batching boundary.
        self.assertFalse(re.findall(r"\(pvkCmd\w+\)\s*\(", backend))

    def test_depth_and_shader_fallbacks(self):
        compiler = os.getenv("GLSLANG_VALIDATOR") or shutil.which("glslangValidator") or shutil.which("glslang")
        icds = sorted(Path("/usr/share/vulkan/icd.d").glob("lvp_icd*.json"))
        if not compiler or not icds:
            self.skipTest("requires glslang and a Mesa lavapipe ICD")
        env = dict(os.environ, VK_DRIVER_FILES=str(icds[0]), VK_ICD_FILENAMES=str(icds[0]), LP_NUM_THREADS="1")
        env.pop("PS3RECOMP_VK_SHADOW_INSTANCES", None)
        env.pop("PS3RECOMP_VK_SHADOW_BIND_ELIDE", None)
        with tempfile.TemporaryDirectory() as temp:
            work = Path(temp)
            def run(args, **kwargs):
                return subprocess.run(args, cwd=work, env=env, check=True, **kwargs)
            for stage in ("vert", "frag"):
                run([compiler, "-V", TESTS / f"shadow_instances.{stage}", "-o", f"{stage}.spv"])
            run(["cc", "-std=c11", "-O2", TESTS / "test_shadow_instances.c", "-o", "transform"])
            rows = run(["./transform", "vert.spv", "instanced.spv"], capture_output=True).stdout.split()
            self.assertEqual(sorted(map(int, rows)), [19, 23, 101, 512, 513])
            src = (TESTS / "shadow_instances.vert").read_text()
            for name, text in [("dynamic", src.replace("vp.c[19]", "vp.c[gl_VertexIndex]")),
                               ("uses_instance", src.replace("gl_VertexIndex<<1", "(gl_VertexIndex+gl_InstanceIndex)<<1"))]:
                shader = work / f"{name}.vert"
                shader.write_text(text)
                run([compiler, "-V", shader, "-o", f"{name}.spv"])
                result = subprocess.run(["./transform", f"{name}.spv", "bad.spv"], cwd=work)
                self.assertEqual(result.returncode, 2)
            run(["cc", "-std=c11", "-O2", "-c", TESTS / "shadow_instance_fixture.c", "-o", "fixture.o"])
            run(["c++", "-std=c++17", "-O1", TESTS / "shadow_instance_replay.cpp", "fixture.o", "-lvulkan", "-o", "depth-replay"])
            run(["./depth-replay", "vert.spv", "frag.spv"])
            env["PS3RECOMP_VK_SHADOW_BIND_ELIDE"] = "1"
            run(["./depth-replay", "vert.spv", "frag.spv"])
            env["PS3RECOMP_VK_SHADOW_INSTANCES"] = "0"
            run(["./depth-replay", "vert.spv", "frag.spv"])


if __name__ == "__main__":
    unittest.main()
