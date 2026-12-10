import numpy as np
import pytest
import torch

from ldfvfi.proto import VfiParameters
from ldfvfi.server.session_runner import LinearBlendSession, SkipConcatSession, compute_schedule
from ldfvfi.testing.mock_model import MockModel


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


def test_session_state_machine_flow(session_params):
    """Verifies state machine transitions across sequence calls: FIRST -> SKIP -> CONCAT -> LAST."""
    model = MockModel()
    session = SkipConcatSession(
        session_id="session-flow",
        params=session_params,
        model=model,
        device="cpu",
        dtype=torch.float32,
    )

    # 15 input keyframes, 3 channels, 32x32 resolution
    input_frames = torch.randint(0, 256, (15, 3, 32, 32), dtype=torch.uint8)

    # Step 1: FIRST chunk (chunk_index=0, is_last=False)
    out_first = session.interpolate_chunk(chunk_index=0, input_tensor=input_frames, is_last=False)
    assert out_first.dim() == 4
    assert out_first.shape[1:] == (3, 32, 32)
    assert out_first.dtype == torch.uint8
    assert session.x0_prev is not None
    assert session.x0_skip is None
    assert session.x0_prev_ is None
    saved_prev = session.x0_prev

    # Step 2: SKIP chunk (chunk_index=1, is_last=False)
    out_skip = session.interpolate_chunk(chunk_index=1, input_tensor=input_frames, is_last=False)
    assert out_skip.dim() == 4
    assert out_skip.shape[1:] == (3, 32, 32)
    assert out_skip.dtype == torch.uint8
    # x0_prev must be untouched from FIRST chunk
    assert torch.equal(session.x0_prev, saved_prev)
    assert session.x0_skip is not None
    assert session.x0_prev_ is not None
    saved_skip = session.x0_skip
    saved_prev_next = session.x0_prev_

    # Step 3: CONCAT chunk (infilling) (chunk_index=2, is_last=False)
    out_concat = session.interpolate_chunk(chunk_index=2, input_tensor=input_frames, is_last=False)
    assert out_concat.dim() == 4
    assert out_concat.shape[1:] == (3, 32, 32)
    assert out_concat.dtype == torch.uint8
    # After CONCAT: x0_prev should advance to x0_prev_, and skip latents reset
    assert torch.equal(session.x0_prev, saved_prev_next)
    assert session.x0_skip is None
    assert session.x0_prev_ is None

    # Step 4: LAST chunk (chunk_index=3, is_last=True)
    out_last = session.interpolate_chunk(chunk_index=3, input_tensor=input_frames, is_last=True)
    assert out_last.dim() == 4
    assert out_last.shape[1:] == (3, 32, 32)
    assert out_last.dtype == torch.uint8
    # Latents should be cleared after LAST chunk
    assert session.x0_prev is None
    assert session.x0_skip is None
    assert session.x0_prev_ is None


def test_session_standalone(session_params):
    model = MockModel()
    session = SkipConcatSession(
        session_id="session-standalone",
        params=session_params,
        model=model,
        device="cpu",
        dtype=torch.float32,
    )
    input_frames = torch.randint(0, 256, (15, 3, 32, 32), dtype=torch.uint8)

    # chunk_index=0 with is_last=True -> standalone
    out = session.interpolate_chunk(chunk_index=0, input_tensor=input_frames, is_last=True)
    assert out.dim() == 4
    assert out.shape[1:] == (3, 32, 32)
    assert out.dtype == torch.uint8
    assert session.x0_prev is None
    assert session.x0_skip is None


def test_session_last_without_prev(session_params):
    """Tests LAST chunk executed directly when x0_prev is None."""
    model = MockModel()
    session = SkipConcatSession(
        session_id="session-last-standalone",
        params=session_params,
        model=model,
        device="cpu",
        dtype=torch.float32,
    )
    input_frames = torch.randint(0, 256, (15, 3, 32, 32), dtype=torch.uint8)

    out = session.interpolate_chunk(chunk_index=1, input_tensor=input_frames, is_last=True)
    assert out.dim() == 4
    assert out.shape[1:] == (3, 32, 32)
    assert session.x0_prev is None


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
