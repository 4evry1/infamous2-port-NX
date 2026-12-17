"""Check the real adapter's recording boundary against the SDK blit contract."""
from pathlib import Path
import re
import unittest


PROCESSOR = Path(__file__).resolve().parents[1] / "lsfg_processor.cpp"


class TransferBarriers(unittest.TestCase):
    def test_adapter_supplies_each_transition_to_its_blit(self):
        source = PROCESSOR.read_text()
        start = source.index("VkResult LsfgProcessor::SubmitCapture(")
        end = source.index("void LsfgProcessor::ResetInternal()", start)
        transfers = source[start:end]

        # The pinned blit records ALL_COMMANDS -> TRANSFER even with an empty
        # list. A separate insertBarriers call adds an unnecessary broad stall.
        self.assertNotIn(".insertBarriers(", transfers)
        before_lists = re.findall(r"commands\.blitImage\(\s*[^,]+,\s*barriers_\.Before\(\{", transfers)
        self.assertEqual(len(before_lists), 5)  # capture, seed, generated, HUD, restore
        for transitions in ("to_transfer_src, source_to_dst", "to_transfer_src, seed_to_dst"):
            self.assertIn(f"barriers_.Before({{{transitions}}})", transfers)
        self.assertEqual(transfers.count("barriers_.After({"), 5)


if __name__ == "__main__":
    unittest.main()
