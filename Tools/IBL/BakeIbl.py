#!/usr/bin/env python3
"""Bake a Radiance HDR panorama into linear, uncompressed DX10 DDS IBL maps."""

import argparse
import math
import struct
from pathlib import Path

import numpy as np


PI = np.float32(math.pi)


def load_hdr(path):
    with path.open("rb") as stream:
        if not stream.readline().startswith(b"#?"):
            raise ValueError("Not a Radiance HDR image")
        while True:
            line = stream.readline()
            if not line:
                raise ValueError("Incomplete HDR header")
            if line == b"\n":
                break
        parts = stream.readline().split()
        if len(parts) != 4 or parts[0] != b"-Y" or parts[2] != b"+X":
            raise ValueError("Expected -Y height +X width HDR orientation")
        height, width = int(parts[1]), int(parts[3])
        if not 8 <= width <= 32767 or height < 1:
            raise ValueError("Unsupported HDR dimensions")
        rgbe = np.empty((height, width, 4), dtype=np.uint8)
        for y in range(height):
            marker = stream.read(4)
            if len(marker) != 4 or marker[:2] != b"\x02\x02" or (marker[2] << 8 | marker[3]) != width:
                raise ValueError("Expected Radiance RLE scanline")
            for channel in range(4):
                x = 0
                while x < width:
                    code = stream.read(1)
                    if not code or code[0] == 0:
                        raise ValueError("Invalid HDR RLE")
                    count = code[0]
                    if count > 128:
                        count -= 128
                        value = stream.read(1)
                        if not value or x + count > width:
                            raise ValueError("Invalid HDR run")
                        rgbe[y, x:x + count, channel] = value[0]
                    else:
                        value = stream.read(count)
                        if len(value) != count or x + count > width:
                            raise ValueError("Invalid HDR literal")
                        rgbe[y, x:x + count, channel] = np.frombuffer(value, dtype=np.uint8)
                    x += count
    scale = np.ldexp(np.ones((height, width), dtype=np.float32), rgbe[..., 3].astype(np.int32) - 136)
    scale[rgbe[..., 3] == 0] = 0
    return rgbe[..., :3].astype(np.float32) * scale[..., None]


def save_dds(path, faces, format_id):
    # faces is in D3D cube face order; each face contains the complete mip chain.
    height, width, channels = faces[0][0].shape
    if channels != 4:
        raise ValueError("DDS output must be RGBA")
    mip_count = len(faces[0])
    cube = len(faces) == 6
    flags = 0x100F | (0x20000 if mip_count > 1 else 0)
    caps = 0x1000 | (0x400008 if mip_count > 1 else 0) | (0x8 if cube else 0)
    caps2 = 0xFE00 if cube else 0
    header = struct.pack("<7I11I", 124, flags, height, width, width * 8, 0, mip_count, *([0] * 11))
    pixel_format = struct.pack("<8I", 32, 4, struct.unpack("<I", b"DX10")[0], 0, 0, 0, 0, 0)
    header += pixel_format + struct.pack("<5I", caps, caps2, 0, 0, 0)
    header += struct.pack("<5I", format_id, 3, 4 if cube else 0, 1, 0)
    with path.open("wb") as stream:
        stream.write(b"DDS " + header)
        for face in faces:
            for image in face:
                stream.write(np.asarray(image, dtype="<f2").tobytes())


def normalize(v):
    return v / np.maximum(np.linalg.norm(v, axis=-1, keepdims=True), 1e-20)


def face_directions(face, size):
    u = (np.arange(size, dtype=np.float32) + 0.5) * (2.0 / size) - 1.0
    x, y = np.meshgrid(u, u)
    one = np.ones_like(x)
    directions = (
        (one, -y, -x), (-one, -y, x), (x, one, y),
        (x, -one, -y), (x, -y, one), (-x, -y, -one),
    )
    return normalize(np.stack(directions[face], axis=-1)).reshape(-1, 3)


def sample_panorama(image, direction):
    h, w, _ = image.shape
    u = np.arctan2(direction[..., 2], direction[..., 0]) / (2 * PI) + 0.5
    v = np.arccos(np.clip(direction[..., 1], -1, 1)) / PI
    x = u * w - 0.5
    y = np.clip(v * h - 0.5, 0, h - 1)
    x0 = np.floor(x).astype(np.int32)
    y0 = np.floor(y).astype(np.int32)
    fx = (x - x0)[..., None]
    fy = (y - y0)[..., None]
    x1 = (x0 + 1) % w
    x0 %= w
    y1 = np.minimum(y0 + 1, h - 1)
    top = image[y0, x0] * (1 - fx) + image[y0, x1] * fx
    bottom = image[y1, x0] * (1 - fx) + image[y1, x1] * fx
    return top * (1 - fy) + bottom * fy


def hammersley(count):
    bits = np.arange(count, dtype=np.uint32)
    bits = (bits << 16) | (bits >> 16)
    bits = ((bits & 0x55555555) << 1) | ((bits & 0xAAAAAAAA) >> 1)
    bits = ((bits & 0x33333333) << 2) | ((bits & 0xCCCCCCCC) >> 2)
    bits = ((bits & 0x0F0F0F0F) << 4) | ((bits & 0xF0F0F0F0) >> 4)
    bits = ((bits & 0x00FF00FF) << 8) | ((bits & 0xFF00FF00) >> 8)
    return np.stack((np.arange(count, dtype=np.float32) / count,
                     bits.astype(np.float32) * np.float32(2.3283064365386963e-10)), axis=1)


def tangent_basis(n):
    up = np.zeros_like(n)
    up[:, 1] = 1
    up[np.abs(n[:, 1]) > 0.999] = (1, 0, 0)
    tangent = normalize(np.cross(up, n))
    return tangent, np.cross(n, tangent)


def bake_face(image, normals, size, samples, roughness=None):
    xi = hammersley(samples)
    phi = 2 * PI * xi[:, 0]
    if roughness is None:
        cos_theta = np.sqrt(1 - xi[:, 1])
    else:
        alpha2 = np.float32(roughness ** 4)
        cos_theta = np.sqrt((1 - xi[:, 1]) / (1 + (alpha2 - 1) * xi[:, 1]))
    sin_theta = np.sqrt(np.maximum(0, 1 - cos_theta * cos_theta))
    local = np.stack((np.cos(phi) * sin_theta, np.sin(phi) * sin_theta, cos_theta), axis=1)
    result = np.empty((len(normals), 3), dtype=np.float32)
    for start in range(0, len(normals), 256):
        n = normals[start:start + 256]
        tangent, bitangent = tangent_basis(n)
        directions = (tangent[:, None, :] * local[None, :, 0, None]
                      + bitangent[:, None, :] * local[None, :, 1, None]
                      + n[:, None, :] * local[None, :, 2, None])
        if roughness is None:
            result[start:start + len(n)] = sample_panorama(image, directions).mean(axis=1)
        else:
            h_dot_v = np.maximum(np.sum(n[:, None, :] * directions, axis=2), 0)
            reflected = 2 * h_dot_v[..., None] * directions - n[:, None, :]
            n_dot_l = np.maximum(np.sum(n[:, None, :] * reflected, axis=2), 0)
            radiance = sample_panorama(image, reflected)
            result[start:start + len(n)] = np.sum(radiance * n_dot_l[..., None], axis=1) / np.maximum(
                np.sum(n_dot_l, axis=1, keepdims=True), 1e-8)
    rgba = np.ones((size * size, 4), dtype=np.float32)
    rgba[:, :3] = result
    return rgba.reshape(size, size, 4)


def bake_brdf(size, samples):
    xi = hammersley(samples)
    phi = 2 * PI * xi[:, 0]
    result = np.ones((size, size, 4), dtype=np.float32)
    result[..., :3] = 0
    nv = (np.arange(size, dtype=np.float32) + 0.5) / size
    view = np.stack((np.sqrt(1 - nv * nv), np.zeros_like(nv), nv), axis=1)
    for y in range(size):
        roughness = (y + 0.5) / size
        alpha2 = roughness ** 4
        hz = np.sqrt((1 - xi[:, 1]) / (1 + (alpha2 - 1) * xi[:, 1]))
        hs = np.sqrt(np.maximum(0, 1 - hz * hz))
        half = np.stack((np.cos(phi) * hs, np.sin(phi) * hs, hz), axis=1)
        vh = np.maximum(view @ half.T, 0)
        nl = np.maximum(2 * vh * hz[None, :] - nv[:, None], 0)
        k = roughness * roughness / 2
        gv = nv[:, None] / (nv[:, None] * (1 - k) + k)
        gl = nl / np.maximum(nl * (1 - k) + k, 1e-8)
        visibility = gv * gl * vh / np.maximum(hz[None, :] * nv[:, None], 1e-8)
        visibility *= nl > 0
        fresnel = (1 - vh) ** 5
        result[y, :, 0] = np.mean((1 - fresnel) * visibility, axis=1)
        result[y, :, 1] = np.mean(fresnel * visibility, axis=1)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--size", type=int, default=256)
    parser.add_argument("--irradiance-size", type=int, default=32)
    parser.add_argument("--samples", type=int, default=1024)
    parser.add_argument("--lut-size", type=int, default=256)
    args = parser.parse_args()
    if args.size < 2 or args.size & (args.size - 1) or args.irradiance_size < 1 or args.samples < 1 or args.lut_size < 1:
        parser.error("size must be a power of two and other dimensions and samples must be positive")
    image = load_hdr(args.input)
    if not np.all(np.isfinite(image)) or np.any(image < 0) or np.any(image > 65504):
        raise ValueError("HDR radiance must be finite and fit in float16")
    args.output.mkdir(parents=True, exist_ok=True)
    mip_count = int(math.log2(args.size)) + 1
    environment, irradiance, prefiltered = [], [], []
    for face in range(6):
        print(f"Baking face {face + 1}/6", flush=True)
        n = face_directions(face, args.size)
        rgba = np.ones((args.size * args.size, 4), dtype=np.float32)
        rgba[:, :3] = sample_panorama(image, n)
        environment.append([rgba.reshape(args.size, args.size, 4)])
        ni = face_directions(face, args.irradiance_size)
        irradiance.append([bake_face(image, ni, args.irradiance_size, args.samples)])
        mips = [environment[-1][0]]
        for mip in range(1, mip_count):
            size = max(1, args.size >> mip)
            mips.append(bake_face(image, face_directions(face, size), size, args.samples, mip / (mip_count - 1)))
        prefiltered.append(mips)
    save_dds(args.output / "environment.dds", environment, 10)
    save_dds(args.output / "irradiance.dds", irradiance, 10)
    save_dds(args.output / "prefiltered.dds", prefiltered, 10)
    save_dds(args.output / "brdf.dds", [[bake_brdf(args.lut_size, args.samples)]], 10)


if __name__ == "__main__":
    main()
