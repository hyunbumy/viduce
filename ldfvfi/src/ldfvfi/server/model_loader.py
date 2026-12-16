import json
import logging
from pathlib import Path
from typing import Any, Dict, List, Optional
import torch

from ldfvfi.models.precond import (
    MaskSpatialTiledEncoder3D,
    Precond,
    Wan2_1SpatialTiledConditionEncoder3Dv2,
)
from ldfvfi.models.transformer_wan import WanRotaryPosEmbed, WanTransformer3DModel

logger = logging.getLogger(__name__)

TRANSFORMER_SUBDIR = "transformer"
DIT_CONFIG_FILENAME = "config.json"
DIT_WEIGHTS_FILENAME = "diffusion_pytorch_model.safetensors"
DIT_INDEX_FILENAME = "diffusion_pytorch_model.safetensors.index.json"
VAE_FILENAME = "Wan2.1_VAE_cond_v2.pth"

DEFAULT_TILE_KWARGS: Dict[str, int] = {
    "tile_sample_min_height": 128,
    "tile_sample_min_width": 128,
    "tile_sample_min_time": 20,
    "tile_sample_stride_height": 96,
    "tile_sample_stride_width": 96,
    "spatial_compression_ratio": 8,
    "temporal_compression_ratio": 4,
}


def resolve_default_dtype(device: str) -> torch.dtype:
    """Returns float32 for CPU devices and bfloat16 for accelerators."""
    if str(device).startswith("cpu"):
        return torch.float32
    return torch.bfloat16


def _resolve_safetensors_files(transformer_dir: Path) -> List[Path]:
    single_file = transformer_dir / DIT_WEIGHTS_FILENAME
    if single_file.is_file():
        return [single_file]

    index_file = transformer_dir / DIT_INDEX_FILENAME
    if index_file.is_file():
        with open(index_file, "r") as f:
            weight_map = json.load(f).get("weight_map", {})
        shard_names = sorted(set(weight_map.values()))
        if not shard_names:
            raise ValueError(f"Empty weight_map in shard index '{index_file}'")
        shard_paths: List[Path] = []
        for shard_name in shard_names:
            shard_path = transformer_dir / shard_name
            if not shard_path.is_file():
                raise FileNotFoundError(
                    f"Shard '{shard_path}' referenced by '{index_file}' not found"
                )
            shard_paths.append(shard_path)
        return shard_paths

    raise FileNotFoundError(
        f"No DiT weights found in '{transformer_dir}' "
        f"(expected '{DIT_WEIGHTS_FILENAME}' or '{DIT_INDEX_FILENAME}')"
    )


def _load_safetensors_state_dict(
    transformer_dir: Path,
    device: str,
    dtype: torch.dtype,
) -> Dict[str, torch.Tensor]:
    """Streams safetensors weights one tensor at a time, casting to `dtype` before moving to `device`."""
    from safetensors import safe_open

    state_dict: Dict[str, torch.Tensor] = {}
    for path in _resolve_safetensors_files(transformer_dir):
        with safe_open(str(path), framework="pt", device="cpu") as f:
            for key in f.keys():
                # Cast on CPU before transferring so accelerators never allocate an fp32 staging copy.
                tensor = f.get_tensor(key).to(dtype=dtype)
                state_dict[key] = tensor.to(device=device)
    return state_dict


def _load_transformer(
    transformer_dir: Path,
    config_path: Optional[str],
    device: str,
    dtype: torch.dtype,
) -> WanTransformer3DModel:
    if not transformer_dir.is_dir():
        raise FileNotFoundError(f"Transformer directory not found: '{transformer_dir}'")

    resolved_cfg = (
        Path(config_path) if config_path is not None else transformer_dir / DIT_CONFIG_FILENAME
    )
    if not resolved_cfg.is_file():
        raise FileNotFoundError(f"DiT config file not found: '{resolved_cfg}'")

    logger.info("Loading WanTransformer3DModel from '%s' (config='%s')", transformer_dir, resolved_cfg)
    with open(resolved_cfg, "r") as f:
        config = json.load(f)

    # Construct the module graph on the meta device (0 bytes allocated) and assign
    # streamed weights by reference to avoid doubling RAM/VRAM during load.
    with torch.device("meta"):
        transformer = WanTransformer3DModel.from_config(config)

    # Rebuild the non-checkpoint rotary position frequency table on CPU.
    transformer.rope = WanRotaryPosEmbed(
        transformer.config.attention_head_dim,
        tuple(transformer.config.patch_size),
        transformer.config.rope_max_seq_len,
    )

    state_dict = _load_safetensors_state_dict(transformer_dir, device=device, dtype=dtype)
    missing, unexpected = transformer.load_state_dict(state_dict, strict=False, assign=True)
    if missing:
        raise RuntimeError(
            f"DiT checkpoint in '{transformer_dir}' is missing {len(missing)} required keys: "
            f"{missing[:5]}"
        )
    if unexpected:
        logger.warning(
            "Unexpected %d keys when loading WanTransformer3DModel: %s", len(unexpected), unexpected[:5]
        )
    return transformer


def load_ldfvfi_model(
    model_dir: str,
    config_path: Optional[str] = None,
    device: str = "cuda",
    dtype: Optional[torch.dtype] = None,
    vae_path: Optional[str] = None,
    vae_batch_size: int = 2,
    vae_cfg: Optional[Dict[str, Any]] = None,
    tile_kwargs: Optional[Dict[str, int]] = None,
) -> Precond:
    """Instantiates and loads weights for the LDF-VFI Precond model.

    Expects the official HuggingFace (`onecat-ai/LDF-VFI`) directory layout:
        <model_dir>/
            transformer/
                config.json
                diffusion_pytorch_model.safetensors (or .safetensors.index.json)
            Wan2.1_VAE_cond_v2.pth
    """
    model_root = Path(model_dir)
    if not model_root.is_dir():
        raise FileNotFoundError(f"Model directory does not exist: '{model_root}'")

    resolved_vae_path = Path(vae_path) if vae_path is not None else model_root / VAE_FILENAME
    if not resolved_vae_path.is_file():
        raise FileNotFoundError(f"Conditional VAE checkpoint not found: '{resolved_vae_path}'")

    resolved_dtype = resolve_default_dtype(device) if dtype is None else dtype
    resolved_tile_kwargs = dict(DEFAULT_TILE_KWARGS)
    if tile_kwargs is not None:
        resolved_tile_kwargs.update(tile_kwargs)

    transformer = _load_transformer(
        model_root / TRANSFORMER_SUBDIR,
        config_path=config_path,
        device=device,
        dtype=resolved_dtype,
    )

    vae = Wan2_1SpatialTiledConditionEncoder3Dv2(
        vae_path=str(resolved_vae_path),
        batch_size=vae_batch_size,
        dtype=resolved_dtype,
        vae_cfg=vae_cfg,
        **resolved_tile_kwargs,
    )
    vae.init(device)

    msk_encoder = MaskSpatialTiledEncoder3D(**resolved_tile_kwargs)

    model = Precond(
        transformer=transformer,
        vae=vae,
        lq_encoder=vae,
        msk_encoder=msk_encoder,
    )
    model.eval()
    model.requires_grad_(False)
    return model
