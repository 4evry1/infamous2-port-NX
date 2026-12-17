"""Exercise the actual LSFG barrier storage with an allocation counter."""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest


class ImageBarrierStorageTest(unittest.TestCase):
    def test_hot_path_keeps_both_barrier_lists_without_reallocation(self):
        processor = Path(__file__).resolve().parents[1] / "lsfg_processor.cpp"
        match = re.search(r"^class ImageBarrierLists \{.*?^\};",
                          processor.read_text(), re.MULTILINE | re.DOTALL)
        self.assertIsNotNone(match)
        with tempfile.TemporaryDirectory() as work:
            source = Path(work) / "barriers.cpp"
            binary = Path(work) / "barriers"
            source.write_text(PREAMBLE + match.group() + SCENARIO)
            subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            str(source), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


PREAMBLE = r"""
#include <cassert>
#include <cstdlib>
#include <initializer_list>
#include <new>
#include <vector>

static unsigned allocations;
void* operator new(std::size_t count) {
    ++allocations;
    if (void* p = std::malloc(count)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

namespace vk {
struct Barrier { unsigned source; unsigned destination; };
}
"""

SCENARIO = r"""
int main() {
    ImageBarrierLists lists;
    const unsigned before = allocations;
    for (unsigned frame = 0; frame < 1000; ++frame) {
        const auto& pre = lists.Before({{frame, 1}, {frame, 2}});
        const auto& post = lists.After({{1, frame}, {2, frame}});
        assert(pre.size() == 2 && post.size() == 2);
        assert(pre[0].source == frame && pre[1].destination == 2);
        assert(post[0].source == 1 && post[1].destination == frame);
        assert(lists.Before({}).empty());
        assert(post.size() == 2 && post[1].source == 2);
    }
    assert(allocations == before);
}
"""
