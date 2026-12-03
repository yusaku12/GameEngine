import struct
import tempfile
import unittest
from pathlib import Path

import numpy as np

import BakeIbl


class BakeIblTests(unittest.TestCase):
    def test_constant_environment_preserves_radiance(self):
        image = np.full((16, 32, 3), (0.25, 1.0, 4.0), dtype=np.float32)
        for face in range(6):
            normals = BakeIbl.face_directions(face, 4)
            for roughness in (None, 0.1, 0.5, 1.0):
                result = BakeIbl.bake_face(image, normals, 4, 256, roughness)
                np.testing.assert_allclose(result[..., :3], np.broadcast_to(image[0, 0], (4, 4, 3)),
                                           rtol=2e-5, atol=2e-5)

    def test_cube_face_axes(self):
        expected = np.array(((1, 0, 0), (-1, 0, 0), (0, 1, 0), (0, -1, 0),
                             (0, 0, 1), (0, 0, -1)), dtype=np.float32)
        actual = np.stack([BakeIbl.face_directions(face, 1)[0] for face in range(6)])
        np.testing.assert_array_equal(actual, expected)

    def test_brdf_is_finite_and_white_furnace_does_not_gain_energy(self):
        lut = BakeIbl.bake_brdf(32, 2048)
        self.assertTrue(np.all(np.isfinite(lut)))
        self.assertTrue(np.all(lut[..., :2] >= 0))
        self.assertLess(float(np.max(lut[..., 0] + lut[..., 1])), 1.02)
        self.assertGreater(float(lut[0, -1, 0] + lut[0, -1, 1]), 0.99)

    def test_dds_cube_contains_all_faces_and_mips(self):
        face = [np.ones((4, 4, 4)), np.ones((2, 2, 4)), np.ones((1, 1, 4))]
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "cube.dds"
            BakeIbl.save_dds(path, [face] * 6, 10)
            data = path.read_bytes()
        self.assertEqual(data[:4], b"DDS ")
        self.assertEqual(struct.unpack_from("<I", data, 28)[0], 3)
        self.assertEqual(struct.unpack_from("<I", data, 136)[0], 4)
        self.assertEqual(len(data), 148 + 6 * (16 + 4 + 1) * 8)


if __name__ == "__main__":
    unittest.main()
