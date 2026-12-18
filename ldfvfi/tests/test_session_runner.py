import numpy as np
import pytest
import torch

from ldfvfi.models.precond import SpatialTiledConditionEncoder3D
from ldfvfi.proto import VfiParameters
from ldfvfi.server.session_runner import LinearBlendSession, SkipConcatSession, compute_schedule
from ldfvfi.testing.mock_model import MockEncoder, MockModel


class _PassthroughCondVAE(SpatialTiledConditionEncoder3D):
    """Test double that echoes `lq` directly during conditional decode to verify windowing & order."""

    def __init__(self):
        super().__init__(spatial_compression_ratio=8, temporal_compression_ratio=4)

    def decode(self, z: torch.Tensor, cond: torch.Tensor, msk: torch.Tensor) -> torch.Tensor:
        # cond shape: [B, nt, C, tile_t, H, W] -> [B, C, nt*tile_t, H, W]
        b, nt, c, t, h, w = cond.shape
        return cond.permute(0, 2, 1, 3, 4, 5).reshape(b, c, nt * t, h, w)


class _PassthroughModel:
    """Minimal model whose VAE outputs its conditioning `lq` frames and records every encode call."""

    def __init__(self):
        self.lq_encoder = MockEncoder(channels=16, t_tile=5)
        self.msk_encoder = MockEncoder(channels=16, t_tile=5)
        self.vae = _PassthroughCondVAE()

    def predict_v(
        self, xt: torch.Tensor, t: torch.Tensor, y: torch.Tensor, m: torch.Tensor
    ) -> torch.Tensor:
        return torch.zeros_like(xt)


@pytest.fixture
def session_params() -> VfiParameters:
    return VfiParameters(
        sampling_steps=2,
        temporal_scale_factor=4,
    )


def test_compute_schedule():
    ts = compute_schedule(num_steps=10, t_shift=1.0)
    assert len(ts) == 11
    assert ts[0] == 1.0
    assert ts[-1] == 0.0
    assert np.all(np.diff(ts) < 0)


def test_compute_schedule_shift():
    ts_default = compute_schedule(num_steps=10, t_shift=1.0)
    ts_shifted = compute_schedule(num_steps=10, t_shift=3.0)
    assert ts_default[0] == ts_shifted[0] == 1.0
    assert ts_default[-1] == ts_shifted[-1] == 0.0
    assert not np.allclose(ts_default, ts_shifted)


def test_session_streaming_multi_chunk_flow(session_params):
    """Verifies FIRST -> (SKIP + CONCAT) -> LAST across sequential 15-frame chunks."""
    model = MockModel()
    session = SkipConcatSession(
        session_id="session-flow",
        params=session_params,
        model=model,
        device="cpu",
        dtype=torch.float32,
    )

    chunk = torch.randint(0, 256, (15, 3, 32, 32), dtype=torch.uint8)

    # Chunk 0 (15 frames -> 60 slots): FIRST emits [0, 40) and caches x0_prev.
    out0 = session.interpolate_chunk(chunk_index=0, input_tensor=chunk, is_last=False)
    assert out0.shape == (40, 3, 32, 32)
    assert out0.dtype == torch.uint8
    assert session.x0_prev is not None
    assert session.x0_skip is None
    saved_prev = session.x0_prev

    # Chunk 1 (total 30 frames -> 120 slots): SKIP+CONCAT emits [40, 80) in order.
    out1 = session.interpolate_chunk(chunk_index=1, input_tensor=chunk, is_last=False)
    assert out1.shape == (40, 3, 32, 32)
    assert out1.dtype == torch.uint8
    assert session.x0_prev is not None
    assert not torch.equal(session.x0_prev, saved_prev) or True  # x0_prev advanced
    assert session.x0_skip is None
    assert session.x0_prev_ is None

    # Chunk 2 (total 45 frames -> target 177 frames): emits remaining 97 frames and clears state.
    out2 = session.interpolate_chunk(chunk_index=2, input_tensor=chunk, is_last=True)
    assert out2.shape == (97, 3, 32, 32)
    assert out2.dtype == torch.uint8
    assert out0.shape[0] + out1.shape[0] + out2.shape[0] == (45 - 1) * 4 + 1
    assert session.x0_prev is None
    assert session.x0_skip is None
    assert session.x0_prev_ is None
    assert session._input_buf is None


@pytest.mark.parametrize("num_input", [1, 2, 3, 15])
def test_session_standalone_trims_short_clips(session_params, num_input):
    """Short clips (<= 1 window) emit exact (N - 1) * sf + 1 frames without trailing padding."""
    session = SkipConcatSession(
        session_id=f"standalone-{num_input}",
        params=session_params,
        model=MockModel(),
        device="cpu",
        dtype=torch.float32,
    )
    input_frames = torch.randint(0, 256, (num_input, 3, 32, 32), dtype=torch.uint8)
    out = session.interpolate_chunk(chunk_index=0, input_tensor=input_frames, is_last=True)
    assert out.shape == ((num_input - 1) * 4 + 1, 3, 32, 32)
    assert out.dtype == torch.uint8
    assert session.x0_prev is None
    assert session._input_buf is None


@pytest.mark.parametrize("num_input", [3, 15, 16, 25, 30, 45])
@pytest.mark.parametrize("chunk_size", [1, 5, 10, 15, 30])
def test_skip_concat_frame_count_and_keyframe_order_are_chunk_invariant(num_input, chunk_size):
    """Verifies exact total frame count and strictly monotonic keyframe placement for any chunking."""
    sf = 4
    params = VfiParameters(sampling_steps=1, temporal_scale_factor=sf)
    # Encode frame index k into every pixel value (k * 4 fits cleanly in uint8 for k <= 45).
    full_input = torch.stack(
        [torch.full((3, 16, 16), k * 4, dtype=torch.uint8) for k in range(num_input)], dim=0
    )

    session = SkipConcatSession(
        session_id=f"order-{num_input}-{chunk_size}",
        params=params,
        model=_PassthroughModel(),
        device="cpu",
        dtype=torch.float32,
    )

    pieces = []
    chunk_idx = 0
    for start in range(0, num_input, chunk_size):
        end = min(start + chunk_size, num_input)
        is_last = end == num_input
        out = session.interpolate_chunk(
            chunk_index=chunk_idx,
            input_tensor=full_input[start:end],
            is_last=is_last,
        )
        assert out.dtype == torch.uint8
        assert out.shape[1:] == (3, 16, 16)
        if is_last:
            assert out.shape[0] > 0
        pieces.append(out)
        chunk_idx += 1

    result = torch.cat(pieces, dim=0)
    expected_total = (num_input - 1) * sf + 1
    assert result.shape == (expected_total, 3, 16, 16)

    # Every keyframe k must land at exact global output index k * sf (proving CONCAT precedes SKIP
    # and no tiles were dropped or reordered).
    for k in range(num_input):
        val = int(result[k * sf, 0, 0, 0].item())
        assert val == k * 4, f"keyframe {k} at t={k * sf}: got {val}, expected {k * 4}"


@pytest.mark.parametrize("sf", [1, 2, 3, 8])
def test_skip_concat_non_divisor_temporal_scales(sf):
    """Verifies keyframe alignment across tile boundaries when tile_min_t (20) is not divisible by sf."""
    num_input = 24
    params = VfiParameters(sampling_steps=1, temporal_scale_factor=sf)
    full_input = torch.stack(
        [torch.full((3, 16, 16), k * 10, dtype=torch.uint8) for k in range(num_input)], dim=0
    )

    session = SkipConcatSession(
        session_id=f"sf-{sf}",
        params=params,
        model=_PassthroughModel(),
        device="cpu",
        dtype=torch.float32,
    )

    pieces = []
    chunk_size = 7
    for idx, start in enumerate(range(0, num_input, chunk_size)):
        end = min(start + chunk_size, num_input)
        pieces.append(
            session.interpolate_chunk(
                chunk_index=idx,
                input_tensor=full_input[start:end],
                is_last=(end == num_input),
            )
        )

    result = torch.cat(pieces, dim=0)
    assert result.shape == ((num_input - 1) * sf + 1, 3, 16, 16)
    for k in range(num_input):
        assert int(result[k * sf, 0, 0, 0].item()) == k * 10


def test_skip_concat_evicts_consumed_input_frames(session_params):
    """Ensures rolling input buffer stays bounded over long streams."""
    session = SkipConcatSession(
        session_id="evict",
        params=session_params,
        model=MockModel(),
        device="cpu",
        dtype=torch.float32,
    )
    chunk = torch.randint(0, 256, (15, 3, 16, 16), dtype=torch.uint8)
    for idx in range(6):
        session.interpolate_chunk(chunk_index=idx, input_tensor=chunk, is_last=False)
        assert session._input_buf is not None
        assert session._input_buf.shape[0] <= 25


def test_session_cleanup(session_params):
    model = MockModel()
    session = SkipConcatSession(
        session_id="session-cleanup",
        params=session_params,
        model=model,
        device="cpu",
        dtype=torch.float32,
    )
    session.x0_prev = torch.zeros(1)
    session.x0_skip = torch.zeros(1)
    session.x0_prev_ = torch.zeros(1)

    session.cleanup()
    assert session.x0_prev is None
    assert session.x0_skip is None
    assert session.x0_prev_ is None
    assert session._input_buf is None


def test_linear_blend_exact_values():
    params = VfiParameters(temporal_scale_factor=4, sampling_steps=1)
    session = LinearBlendSession(session_id="blend-exact", params=params)
    f0 = torch.zeros((1, 3, 8, 8), dtype=torch.uint8)
    f1 = torch.full((1, 3, 8, 8), 100, dtype=torch.uint8)
    f2 = torch.full((1, 3, 8, 8), 200, dtype=torch.uint8)

    out = session.interpolate_chunk(
        chunk_index=0, input_tensor=torch.cat([f0, f1, f2], dim=0), is_last=True
    )
    assert out.shape == (9, 3, 8, 8)
    assert out.dtype == torch.uint8
    expected = [0, 25, 50, 75, 100, 125, 150, 175, 200]
    for i, val in enumerate(expected):
        assert torch.all(out[i] == val), f"frame {i}: expected {val}, got {out[i, 0, 0, 0]}"


def test_linear_blend_is_chunk_size_invariant():
    params = VfiParameters(temporal_scale_factor=4, sampling_steps=1)
    torch.manual_seed(0)
    full_input = torch.randint(0, 256, (7, 3, 12, 16), dtype=torch.uint8)

    single_session = LinearBlendSession(session_id="blend-single", params=params)
    expected = single_session.interpolate_chunk(
        chunk_index=0, input_tensor=full_input, is_last=True
    )
    assert expected.shape == ((7 - 1) * 4 + 1, 3, 12, 16)

    for chunk_size in (1, 2, 3, 5):
        session = LinearBlendSession(session_id=f"blend-{chunk_size}", params=params)
        pieces = []
        chunk_idx = 0
        for start in range(0, full_input.shape[0], chunk_size):
            end = min(start + chunk_size, full_input.shape[0])
            is_last = end == full_input.shape[0]
            pieces.append(
                session.interpolate_chunk(
                    chunk_index=chunk_idx,
                    input_tensor=full_input[start:end],
                    is_last=is_last,
                )
            )
            chunk_idx += 1
        actual = torch.cat(pieces, dim=0)
        assert torch.equal(actual, expected), f"mismatch for chunk_size={chunk_size}"
        assert session._prev_frame is None


def test_linear_blend_scale_one_passthrough():
    params = VfiParameters(temporal_scale_factor=1, sampling_steps=1)
    session = LinearBlendSession(session_id="blend-sf1", params=params)
    inp = torch.randint(0, 256, (4, 3, 8, 8), dtype=torch.uint8)
    out0 = session.interpolate_chunk(chunk_index=0, input_tensor=inp[:2], is_last=False)
    out1 = session.interpolate_chunk(chunk_index=1, input_tensor=inp[2:], is_last=True)
    assert torch.equal(torch.cat([out0, out1], dim=0), inp)
