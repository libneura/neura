import unittest

from stream_contract import BLOCK_BYTES, MAX_BLOCKS, require_block, stream_block


class StreamContract(unittest.TestCase):
    def test_binary_format_and_order(self):
        value = stream_block(257)
        self.assertEqual(len(value), BLOCK_BYTES)
        self.assertEqual(value[:5], bytes([0, 0, 1, 1, 4]))
        self.assertEqual(value[-1], 4095 % 251)
        require_block(257, value)
        for bad in (value[1:], stream_block(258), value[:-1] + bytes([0])):
            with self.assertRaises(ValueError):
                require_block(257, bad)

    def test_bounded_block_numbers(self):
        for key in (-1, MAX_BLOCKS):
            with self.assertRaises(ValueError):
                stream_block(key)
