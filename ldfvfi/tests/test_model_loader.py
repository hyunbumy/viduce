import json
from pathlib import Path

import pytest
import torch

from ldfvfi.models.precond import (
    MaskSpatialTiledEncoder3D,
    Precond,
    Wan2_1SpatialTiledConditionEncoder3Dv2,
)
from ldfvfi.models.transformer_wan import WanTransformer3DModel
from ldfvfi.models.vae2_1_cond_v2 import WanVAECondition_
from ldfvfi.proto import VfiParameters
from ldfvfi.server.model_loader import load_ldfvfi_model, resolve_default_dtype
from ldfvfi.server.session_runner import SkipConcatSession

TINY_DIT_CFG = {
    "num_attention_heads": 2,
    "attention_head_dim": 32,
    "in_channels": 36,
    "out_channels": 16,
    "ffn_dim": 64,
    "num_layers": 1,
    "text_dim": 64,
    "freq_dim": 32,
    "patch_size": [1, 2, 2],
    "qk_norm": "rms_norm_across_heads",
    "cross_attn_norm": True,
    "eps": 1e-6,
    "rope_max_seq_len": 1024,
}

TINY_VAE_CFG = {
    "dim": 8,
    "z_dim": 16,
    "dim_mult": [1, 1, 1, 1],
    "num_res_blocks": 1,
    "attn_scales": [],
    "temperal_downsample": [False, True, True],
    "dropout": 0.0,
}


def _save_tiny_vae(path: Path) -> WanVAECondition_:
    torch.manual_seed(0)
    vae = WanVAECondition_(**TINY_VAE_CFG).eval()
    torch.save(vae.state_dict(), path)
    return vae


def _save_tiny_dit(model_dir: Path) -> WanTransformer3DModel:
    torch.manual_seed(1)
    dit = WanTransformer3DModel(**TINY_DIT_CFG).eval()
    dit.save_pretrained(model_dir / "transformer")
    return dit


def test_resolve_default_dtype():
    assert resolve_default_dtype("cpu") == torch.float32
    assert resolve_default_dtype("cpu:0") == torch.float32
    assert resolve_default_dtype("cuda") == torch.bfloat16
    assert resolve_default_dtype("cuda:0") == torch.bfloat16


def test_load_ldfvfi_model_missing_dir_raises(tmp_path):
    with pytest.raises(FileNotFoundError, match="Model directory does not exist"):
        load_ldfvfi_model(str(tmp_path / "does_not_exist"), device="cpu")


def test_load_ldfvfi_model_missing_transformer_dir_raises(tmp_path):
    _save_tiny_vae(tmp_path / "Wan2.1_VAE_cond_v2.pth")
    with pytest.raises(FileNotFoundError, match="Transformer directory not found"):
        load_ldfvfi_model(str(tmp_path), device="cpu", vae_cfg=TINY_VAE_CFG)


def test_load_ldfvfi_model_missing_vae_raises(tmp_path):
    _save_tiny_dit(tmp_path)
    with pytest.raises(FileNotFoundError, match="Conditional VAE checkpoint not found"):
        load_ldfvfi_model(str(tmp_path), device="cpu", vae_cfg=TINY_VAE_CFG)


def test_load_ldfvfi_model_sharded_safetensors(tmp_path):
    """Verifies sharded diffusion_pytorch_model.safetensors.index.json loading without accelerate."""
    from safetensors.torch import save_file

    torch.manual_seed(3)
    dit = WanTransformer3DModel(**TINY_DIT_CFG).eval()
    transformer_dir = tmp_path / "transformer"
    transformer_dir.mkdir()
    with open(transformer_dir / "config.json", "w") as f:
        json.dump(dict(dit.config), f)

    items = list(dit.state_dict().items())
    mid = len(items) // 2
    shard1 = dict(items[:mid])
    shard2 = dict(items[mid:])
    shard1_name = "diffusion_pytorch_model-00001-of-00002.safetensors"
    shard2_name = "diffusion_pytorch_model-00002-of-00002.safetensors"
    save_file(shard1, str(transformer_dir / shard1_name))
    save_file(shard2, str(transformer_dir / shard2_name))

    weight_map = {k: shard1_name for k in shard1}
    weight_map.update({k: shard2_name for k in shard2})
    with open(transformer_dir / "diffusion_pytorch_model.safetensors.index.json", "w") as f:
        json.dump({"weight_map": weight_map}, f)

    _save_tiny_vae(tmp_path / "Wan2.1_VAE_cond_v2.pth")
    model = load_ldfvfi_model(str(tmp_path), device="cpu", vae_cfg=TINY_VAE_CFG)

    assert torch.allclose(
        model.transformer.scale_shift_table.float(),
        dit.scale_shift_table.float(),
    )


def test_load_ldfvfi_model_and_standalone_inference(tmp_path):
    """Loads a tiny real Precond model and runs SkipConcatSession standalone on CPU."""
    saved_dit = _save_tiny_dit(tmp_path)
    saved_vae = _save_tiny_vae(tmp_path / "Wan2.1_VAE_cond_v2.pth")

    model = load_ldfvfi_model(
        model_dir=str(tmp_path),
        device="cpu",
        vae_cfg=TINY_VAE_CFG,
    )

    assert isinstance(model, Precond)
    assert isinstance(model.transformer, WanTransformer3DModel)
    assert isinstance(model.vae, Wan2_1SpatialTiledConditionEncoder3Dv2)
    assert model.lq_encoder is model.vae
    assert isinstance(model.msk_encoder, MaskSpatialTiledEncoder3D)
    assert model.vae.vae is not None
    assert model.vae.dtype == torch.float32

    # Verify weights were genuinely restored from disk (not freshly randomized).
    assert torch.allclose(
        model.transformer.scale_shift_table.float(),
        saved_dit.scale_shift_table.float(),
    )
    assert torch.allclose(
        model.vae.vae.conv1.weight.float(),
        saved_vae.conv1.weight.float(),
    )

    # End-to-end inference through SkipConcatSession on a non-tile-aligned resolution (64x64).
    session = SkipConcatSession(
        session_id="real-standalone",
        params=VfiParameters(sampling_steps=1, temporal_scale_factor=4),
        model=model,
        device="cpu",
        dtype=torch.float32,
    )
    input_frames = torch.randint(0, 256, (15, 3, 64, 64), dtype=torch.uint8)
    out = session.interpolate_chunk(chunk_index=0, input_tensor=input_frames, is_last=True)

    assert out.shape == (60, 3, 64, 64)
    assert out.dtype == torch.uint8


def test_load_ldfvfi_model_with_explicit_vae_and_skip_concat_flow(tmp_path):
    """Loads a tiny real model with explicit vae_path and runs FIRST->SKIP->CONCAT->LAST."""
    _save_tiny_dit(tmp_path)
    custom_vae_path = tmp_path / "custom_subdir" / "vae_weights.pth"
    custom_vae_path.parent.mkdir(parents=True)
    _save_tiny_vae(custom_vae_path)

    model = load_ldfvfi_model(
        model_dir=str(tmp_path),
        vae_path=str(custom_vae_path),
        device="cpu",
        vae_cfg=TINY_VAE_CFG,
    )

    session = SkipConcatSession(
        session_id="real-flow",
        params=VfiParameters(sampling_steps=1, temporal_scale_factor=4),
        model=model,
        device="cpu",
        dtype=torch.float32,
    )
    input_frames = torch.randint(0, 256, (15, 3, 64, 64), dtype=torch.uint8)

    out_first = session.interpolate_chunk(chunk_index=0, input_tensor=input_frames, is_last=False)
    assert out_first.shape == (40, 3, 64, 64)
    assert out_first.dtype == torch.uint8
    assert session.x0_prev is not None

    out_skip = session.interpolate_chunk(chunk_index=1, input_tensor=input_frames, is_last=False)
    assert out_skip.shape == (20, 3, 64, 64)
    assert session.x0_skip is not None
    assert session.x0_prev_ is not None

    out_concat = session.interpolate_chunk(chunk_index=2, input_tensor=input_frames, is_last=False)
    assert out_concat.shape == (20, 3, 64, 64)
    assert session.x0_skip is None

    out_last = session.interpolate_chunk(chunk_index=3, input_tensor=input_frames, is_last=True)
    assert out_last.shape == (40, 3, 64, 64)
    assert session.x0_prev is None
