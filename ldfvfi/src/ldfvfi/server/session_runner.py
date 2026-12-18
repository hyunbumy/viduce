from typing import List, Optional, Tuple
from einops import rearrange, repeat
import numpy as np
import torch
import torch.nn.functional as F

from ldfvfi.models.precond import Precond, SpatialTiledConditionEncoder3D, SpatialTiledEncoder3D
from ldfvfi.proto import VfiParameters


def vae_decode(vae, xt: torch.Tensor, **kwargs) -> torch.Tensor:
    """Tiled VAE decoding helper matching Wan VAE specifications."""
    if isinstance(vae, SpatialTiledEncoder3D):
        return vae.decode(xt)
    elif isinstance(vae, SpatialTiledConditionEncoder3D):
        lq = kwargs.get("lq")
        msk = kwargs.get("msk")
        decode_h = xt.shape[-2] * vae.spatial_compression_ratio
        decode_w = xt.shape[-1] * vae.spatial_compression_ratio
        lq = F.pad(lq, (0, decode_w - lq.shape[-1], 0, decode_h - lq.shape[-2]))
        lq = rearrange(lq, "b c (nt t) h w -> b nt c t h w", nt=xt.shape[1])
        msk = msk[..., 0, 0]
        msk = repeat(msk, "b c t -> b c t h w", h=decode_h, w=decode_w)
        msk = rearrange(msk, "b c (nt t) h w -> b nt c t h w", nt=xt.shape[1])
        return vae.decode(xt, lq, msk)
    else:
        raise RuntimeError(f"Unsupported VAE type: {type(vae)}")


def compute_schedule(num_steps: int, t_shift: float = 1.0) -> np.ndarray:
    """Compute shifted linear diffusion time schedule."""
    ts = torch.linspace(1.0, 0.0, steps=num_steps + 1).numpy()
    return t_shift * ts / (1.0 + (t_shift - 1.0) * ts)


class SkipConcatSession:
    """Stateful LDF-VFI diffusion-forcing runner for sequential streaming chunks.

    Accepts arbitrary non-overlapping sequential input chunks and internally
    maintains a rolling input frame buffer so LDF-VFI's 60-frame Skip-Concat
    windows (`FIRST -> (SKIP + CONCAT)* -> LAST`, or `STANDALONE` for short
    clips) operate on exact overlapping temporal windows and always emit output
    frames in strictly monotonic temporal order.

    For an N-frame input stream at scale factor `sf`, emits exactly
    `(N - 1) * sf + 1` frames spanning F_0..F_{N-1}, matching LinearBlendSession.
    """

    def __init__(
        self,
        session_id: str,
        params: VfiParameters,
        model: Optional[Precond] = None,
        device: str = "cpu",
        dtype: torch.dtype = torch.bfloat16,
    ):
        self.session_id = session_id
        self.params = params
        self.model = model
        self.device = device
        self.dtype = dtype

        # Diffusion schedule
        self.num_steps = params.sampling_steps if params.sampling_steps > 0 else 10
        self.t_shift = getattr(params, "t_shift", 1.0) or 1.0
        self.t_cond = getattr(params, "t_cond", 0.1) or 0.1
        self.temporal_sf = params.temporal_scale_factor if params.temporal_scale_factor > 0 else 4
        self.train_num_frames = getattr(params, "train_num_frames", 60) or 60
        self.tile_min_t = getattr(params, "tile_min_t", 20) or 20
        self.nT_cond = 1
        self.nT = self.train_num_frames // self.tile_min_t
        if self.train_num_frames % self.tile_min_t != 0 or self.nT < 3:
            raise ValueError(
                f"train_num_frames ({self.train_num_frames}) must be an integer multiple "
                f">= 3x of tile_min_t ({self.tile_min_t})"
            )

        self.ts = compute_schedule(self.num_steps, self.t_shift)

        # Boundary latent state maintained across calls on `self.device`
        self.x0_prev: Optional[torch.Tensor] = None
        self.x0_skip: Optional[torch.Tensor] = None
        self.x0_prev_: Optional[torch.Tensor] = None

        # Rolling CPU uint8 input buffer and global output timeline cursor
        self._input_buf: Optional[torch.Tensor] = None
        self._buf_start_idx: int = 0
        self._total_input_frames: int = 0
        self._emitted_t: int = 0

    def interpolate_chunk(
        self,
        chunk_index: int,
        input_tensor: torch.Tensor,
        is_last: bool = False,
    ) -> torch.Tensor:
        """Interpolates intermediate motion frames for a sequential chunk.

        Args:
            chunk_index: Monotonically increasing sequence index.
            input_tensor: Input frames of shape [T_in, C, H, W] uint8.
            is_last: Whether this is the final video chunk.

        Returns:
            Generated frames of shape [T_out, C, H, W] uint8 in temporal order.
            May have T_out == 0 on non-last chunks while buffering enough frames
            for the next Skip-Concat window.
        """
        if input_tensor.dim() != 4 or input_tensor.shape[0] == 0:
            raise ValueError(
                f"Expected non-empty 4D tensor [T, C, H, W], got {tuple(input_tensor.shape)}"
            )

        chunk_cpu = input_tensor.detach().cpu().clone()
        if self._input_buf is None:
            self._input_buf = chunk_cpu
            self._buf_start_idx = 0
        else:
            self._input_buf = torch.cat([self._input_buf, chunk_cpu], dim=0)
        self._total_input_frames += chunk_cpu.shape[0]

        _, c, h, w = chunk_cpu.shape
        available_t = (self._total_input_frames - 1) * self.temporal_sf + 1
        received_slots = self._total_input_frames * self.temporal_sf
        window_t = self.train_num_frames
        cond_t = self.nT_cond * self.tile_min_t
        first_emit_t = (self.nT - self.nT_cond) * self.tile_min_t
        pair_emit_t = 2 * (self.nT - 2 * self.nT_cond) * self.tile_min_t

        emitted_pieces: List[torch.Tensor] = []

        with torch.no_grad():
            # Short clip that fits inside a single model window: standalone pass.
            if is_last and self._emitted_t == 0 and available_t <= window_t:
                out = self._interpolate_standalone(start_t=0)[:available_t]
                self._emitted_t = available_t
                self._reset_stream_state()
                return out

            # Step 1: FIRST window once enough frames are buffered.
            if (
                self.x0_prev is None
                and received_slots >= window_t
                and available_t >= first_emit_t
            ):
                emitted_pieces.append(self._interpolate_first(start_t=0))
                self._emitted_t = first_emit_t

            # Step 2: Emit Skip-Concat pairs in exact temporal order while full
            # lookahead windows are available.
            while (
                self.x0_prev is not None
                and received_slots >= self._emitted_t + window_t
                and available_t >= self._emitted_t + pair_emit_t
            ):
                skip_frames = self._interpolate_skip(start_t=self._emitted_t)
                concat_frames = self._interpolate_concat(start_t=self._emitted_t - cond_t)
                emitted_pieces.append(concat_frames)
                emitted_pieces.append(skip_frames)
                self._emitted_t += concat_frames.shape[0] + skip_frames.shape[0]

            # Step 3: On final chunk, flush all remaining frames up to `available_t`.
            if is_last:
                while self._emitted_t < available_t:
                    rem = available_t - self._emitted_t
                    keep_for_next = rem > first_emit_t
                    tail = self._interpolate_last(
                        start_t=self._emitted_t - cond_t if self.x0_prev is not None else self._emitted_t,
                        keep_prev=keep_for_next,
                    )
                    if rem < tail.shape[0]:
                        tail = tail[:rem]
                    emitted_pieces.append(tail)
                    self._emitted_t += tail.shape[0]
                self._reset_stream_state()
            else:
                self._evict_consumed_inputs()

        if not emitted_pieces:
            return torch.empty((0, c, h, w), dtype=torch.uint8)
        if len(emitted_pieces) == 1:
            return emitted_pieces[0]
        return torch.cat(emitted_pieces, dim=0)

    def _evict_consumed_inputs(self) -> None:
        """Drops input frames no longer needed by any future Skip-Concat window."""
        if self._input_buf is None or self._emitted_t == 0:
            return
        min_start_t = max(0, self._emitted_t - self.nT_cond * self.tile_min_t)
        keep_from = min_start_t // self.temporal_sf
        drop = min(max(0, keep_from - self._buf_start_idx), self._input_buf.shape[0] - 1)
        if drop > 0:
            self._input_buf = self._input_buf[drop:]
            self._buf_start_idx += drop

    def _build_window(
        self,
        start_t: int,
        num_frames: int,
    ) -> Tuple[torch.Tensor, torch.Tensor, int, int]:
        """Builds normalized `(lq, msk)` for global output indices `[start_t, start_t + num_frames)`."""
        assert self._input_buf is not None
        buf_len, _, h, w = self._input_buf.shape
        sf = self.temporal_sf

        positions = torch.arange(start_t, start_t + num_frames, dtype=torch.long)
        keyframe_indices = torch.arange(
            self._buf_start_idx, self._buf_start_idx + buf_len, dtype=torch.long
        )
        keyframe_positions = keyframe_indices * sf

        distances = (positions.view(-1, 1) - keyframe_positions.view(1, -1)).abs()
        nearest_local = distances.argmin(dim=1)
        lq = self._input_buf[nearest_local]

        is_keyframe = (positions % sf == 0) & (
            (positions // sf) >= self._buf_start_idx
        ) & ((positions // sf) < self._buf_start_idx + buf_len)

        lq = (
            rearrange(lq, "t c h w -> 1 c t h w")
            .to(device=self.device, dtype=self.dtype)
            .div(127.5)
            .sub(1.0)
        )
        msk_tensor = repeat(is_keyframe, "t -> 1 1 t h w", h=h, w=w).to(
            device=self.device, dtype=self.dtype
        )
        return lq, msk_tensor, h, w

    def _denoise_loop(
        self,
        xt: torch.Tensor,
        y: torch.Tensor,
        m: torch.Tensor,
    ) -> torch.Tensor:
        """Standard flow-matching Euler denoising trajectory."""
        for i in range(self.num_steps):
            t = (
                torch.tensor([self.ts[i]], device=self.device, dtype=self.dtype)
                .expand(xt.shape[:-4])
                .contiguous()
            )
            vt = self.model.predict_v(xt, t, y, m)
            xt = xt + vt * (self.ts[i + 1] - self.ts[i])
        return xt

    def _interpolate_first(self, start_t: int) -> torch.Tensor:
        nT = self.nT
        lq, msk, h, w = self._build_window(start_t, self.train_num_frames)

        y = self.model.lq_encoder.encode(lq, for_train=True)
        m = self.model.msk_encoder.encode(msk, for_train=True)
        xt = torch.randn_like(y)

        xt = self._denoise_loop(xt, y, m)
        xt = xt[:, : nT - self.nT_cond]

        # Cache tail boundary latent for subsequent infilling
        self.x0_prev = xt[:, xt.shape[1] - self.nT_cond :]

        # VAE decode
        xt = rearrange(xt, "1 nt nh nw c t h w -> 1 nt c t (nh h) (nw w)")
        lq_sub = lq[:, :, : (nT - self.nT_cond) * self.tile_min_t]
        msk_sub = msk[:, :, : (nT - self.nT_cond) * self.tile_min_t]

        pred = vae_decode(self.model.vae, xt, lq=lq_sub, msk=msk_sub)[..., :h, :w]
        return self._to_uint8_frames(pred)

    def _interpolate_skip(self, start_t: int) -> torch.Tensor:
        nT = self.nT
        lq, msk, h, w = self._build_window(start_t, self.train_num_frames)

        y = self.model.lq_encoder.encode(lq, for_train=True)
        m = self.model.msk_encoder.encode(msk, for_train=True)
        xt = torch.randn_like(y)

        xt = self._denoise_loop(xt, y, m)
        xt = xt[:, self.nT_cond : nT - self.nT_cond]

        # Cache forward skip boundary latents
        self.x0_skip = xt[:, : self.nT_cond]
        self.x0_prev_ = xt[:, xt.shape[1] - self.nT_cond :]

        # VAE decode
        xt = rearrange(xt, "1 nt nh nw c t h w -> 1 nt c t (nh h) (nw w)")
        lq_sub = lq[:, :, self.nT_cond * self.tile_min_t : (nT - self.nT_cond) * self.tile_min_t]
        msk_sub = msk[:, :, self.nT_cond * self.tile_min_t : (nT - self.nT_cond) * self.tile_min_t]

        pred = vae_decode(self.model.vae, xt, lq=lq_sub, msk=msk_sub)[..., :h, :w]
        return self._to_uint8_frames(pred)

    def _interpolate_concat(self, start_t: int) -> torch.Tensor:
        if self.x0_prev is None or self.x0_skip is None:
            raise RuntimeError("CHUNK_CONCAT called before x0_prev and x0_skip were cached")

        nT = self.nT
        lq, msk, h, w = self._build_window(start_t, self.train_num_frames)

        y = self.model.lq_encoder.encode(lq, for_train=True)
        m = self.model.msk_encoder.encode(msk, for_train=True)

        xt_cat = torch.randn_like(y[:, self.nT_cond : nT - self.nT_cond])
        xt_prev = self.x0_prev * (1.0 - self.t_cond) + torch.randn_like(self.x0_prev) * self.t_cond
        xt_skip = self.x0_skip * (1.0 - self.t_cond) + torch.randn_like(self.x0_skip) * self.t_cond

        t_prev = torch.tensor([self.t_cond]).expand(self.x0_prev.shape[:-4])
        t_skip = torch.tensor([self.t_cond]).expand(self.x0_skip.shape[:-4])

        for i in range(self.num_steps):
            xt = torch.cat([xt_prev, xt_cat, xt_skip], dim=1)
            t_cat = torch.tensor([self.ts[i]]).expand(xt_cat.shape[:-4]).contiguous()
            t = torch.cat([t_prev, t_cat, t_skip], dim=1).to(device=self.device, dtype=self.dtype)
            vt = self.model.predict_v(xt, t, y, m)[:, self.nT_cond : nT - self.nT_cond]
            xt_cat = xt_cat + vt * (self.ts[i + 1] - self.ts[i])

        # Advance previous boundary latent to forward skip boundary
        self.x0_prev = self.x0_prev_
        self.x0_skip = None
        self.x0_prev_ = None

        xt = rearrange(xt_cat, "1 nt nh nw c t h w -> 1 nt c t (nh h) (nw w)")
        lq_sub = lq[:, :, self.nT_cond * self.tile_min_t : (nT - self.nT_cond) * self.tile_min_t]
        msk_sub = msk[:, :, self.nT_cond * self.tile_min_t : (nT - self.nT_cond) * self.tile_min_t]

        pred = vae_decode(self.model.vae, xt, lq=lq_sub, msk=msk_sub)[..., :h, :w]
        return self._to_uint8_frames(pred)

    def _interpolate_last(self, start_t: int, keep_prev: bool = False) -> torch.Tensor:
        nT = self.nT
        lq, msk, h, w = self._build_window(start_t, self.train_num_frames)

        y = self.model.lq_encoder.encode(lq, for_train=True)
        m = self.model.msk_encoder.encode(msk, for_train=True)

        if self.x0_prev is not None:
            xt_tail = torch.randn_like(y[:, self.nT_cond :])
            xt_prev = (
                self.x0_prev * (1.0 - self.t_cond) + torch.randn_like(self.x0_prev) * self.t_cond
            )
            t_prev = torch.tensor([self.t_cond]).expand(self.x0_prev.shape[:-4])

            for i in range(self.num_steps):
                xt = torch.cat([xt_prev, xt_tail], dim=1)
                t_tail = torch.tensor([self.ts[i]]).expand(xt_tail.shape[:-4]).contiguous()
                t = torch.cat([t_prev, t_tail], dim=1).to(device=self.device, dtype=self.dtype)
                vt = self.model.predict_v(xt, t, y, m)[:, self.nT_cond :]
                xt_tail = xt_tail + vt * (self.ts[i + 1] - self.ts[i])
            xt = xt_tail
            lq_sub = lq[:, :, self.nT_cond * self.tile_min_t : nT * self.tile_min_t]
            msk_sub = msk[:, :, self.nT_cond * self.tile_min_t : nT * self.tile_min_t]
        else:
            xt = torch.randn_like(y)
            xt = self._denoise_loop(xt, y, m)
            lq_sub = lq
            msk_sub = msk

        if keep_prev:
            self.x0_prev = xt[:, xt.shape[1] - self.nT_cond :]
            self.x0_skip = None
            self.x0_prev_ = None
        else:
            self.cleanup_latents()

        xt = rearrange(xt, "1 nt nh nw c t h w -> 1 nt c t (nh h) (nw w)")

        pred = vae_decode(self.model.vae, xt, lq=lq_sub, msk=msk_sub)[..., :h, :w]
        return self._to_uint8_frames(pred)

    def _interpolate_standalone(self, start_t: int) -> torch.Tensor:
        """Self-contained chunk without caching boundary latents."""
        lq, msk, h, w = self._build_window(start_t, self.train_num_frames)

        y = self.model.lq_encoder.encode(lq, for_train=True)
        m = self.model.msk_encoder.encode(msk, for_train=True)
        xt = torch.randn_like(y)

        xt = self._denoise_loop(xt, y, m)

        xt = rearrange(xt, "1 nt nh nw c t h w -> 1 nt c t (nh h) (nw w)")
        pred = vae_decode(self.model.vae, xt, lq=lq, msk=msk)[..., :h, :w]
        return self._to_uint8_frames(pred)

    @staticmethod
    def _to_uint8_frames(pred: torch.Tensor) -> torch.Tensor:
        return (
            rearrange(pred, "1 c t h w -> t c h w")
            .add(1.0)
            .mul(127.5)
            .round()
            .clip(0, 255)
            .byte()
        )

    def _reset_stream_state(self) -> None:
        self.cleanup_latents()
        self._input_buf = None
        self._buf_start_idx = 0
        self._total_input_frames = 0
        self._emitted_t = 0

    def cleanup_latents(self) -> None:
        self.x0_prev = None
        self.x0_skip = None
        self.x0_prev_ = None

    def cleanup(self) -> None:
        self._reset_stream_state()
        if torch.cuda.is_available():
            torch.cuda.empty_cache()


class LinearBlendSession:
    """Fast CPU linear frame-blending runner with exact cross-chunk continuity.

    Produces chunk-size-invariant output: for an N-frame stream at factor `sf`,
    emits `(N - 1) * sf + 1` frames spanning F_0..F_{N-1} regardless of how the
    stream is partitioned into chunks:
      - Chunk 0 emits F_0 followed by `sf` blended steps (alpha = 1/sf .. 1.0)
        for each consecutive pair in the chunk (`(T_in - 1) * sf + 1` frames).
      - Subsequent chunks prepend the cached tail frame of the previous chunk
        and emit `sf` blended steps per pair (`T_in * sf` frames).
    """

    def __init__(self, session_id: str, params: VfiParameters):
        self.session_id = session_id
        self.temporal_sf = (
            params.temporal_scale_factor if params.temporal_scale_factor > 0 else 4
        )
        self._prev_frame: Optional[torch.Tensor] = None

    def interpolate_chunk(
        self,
        chunk_index: int,
        input_tensor: torch.Tensor,
        is_last: bool = False,
    ) -> torch.Tensor:
        if input_tensor.dim() != 4 or input_tensor.shape[0] == 0:
            raise ValueError(
                f"Expected non-empty 4D tensor [T, C, H, W], got {tuple(input_tensor.shape)}"
            )

        frames_f = input_tensor.to(dtype=torch.float32)
        outputs = []

        if chunk_index == 0 or self._prev_frame is None:
            outputs.append(input_tensor[0:1].clone())
            seq = frames_f
        else:
            seq = torch.cat([self._prev_frame.unsqueeze(0), frames_f], dim=0)

        num_pairs = seq.shape[0] - 1
        if num_pairs > 0:
            # Alphas in (0, 1]: 1/sf, 2/sf, ..., sf/sf (= 1.0).
            alphas = torch.arange(
                1, self.temporal_sf + 1, dtype=torch.float32, device=seq.device
            ).view(1, self.temporal_sf, 1, 1, 1) / float(self.temporal_sf)
            a = seq[:-1].unsqueeze(1)  # [P, 1, C, H, W]
            b = seq[1:].unsqueeze(1)  # [P, 1, C, H, W]
            blended = (
                ((1.0 - alphas) * a + alphas * b).round().clamp(0, 255).to(torch.uint8)
            )
            outputs.append(
                blended.reshape(num_pairs * self.temporal_sf, *input_tensor.shape[1:])
            )

        if is_last:
            self._prev_frame = None
        else:
            self._prev_frame = frames_f[-1].clone()

        return torch.cat(outputs, dim=0)

    def cleanup(self) -> None:
        self._prev_frame = None
