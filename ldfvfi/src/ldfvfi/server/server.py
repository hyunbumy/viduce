import argparse
from concurrent import futures
import logging
import os
import signal
import threading
from typing import Optional
import grpc

from ldfvfi.proto.service_pb2_grpc import add_LdfVfiServiceServicer_to_server
from ldfvfi.server.model_holder import ModelHolder, create_mock_model_holder
from ldfvfi.server.model_loader import load_ldfvfi_model, resolve_default_dtype
from ldfvfi.server.service import LdfVfiService
from ldfvfi.server.session import VALID_RUN_MODES

logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s [%(levelname)s] %(name)s: %(message)s",
)
logger = logging.getLogger("ldfvfi.server")


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="LDF-VFI Video Frame Interpolation Daemon")
    parser.add_argument("--port", type=int, default=50051, help="TCP port to bind gRPC server")
    parser.add_argument("--uds", type=str, default=None, help="Unix domain socket path to bind gRPC server")
    parser.add_argument("--model-dir", type=str, default="models", help="Directory containing model checkpoints")
    parser.add_argument("--config-path", type=str, default=None, help="Path to DiT model configuration JSON")
    parser.add_argument("--vae-path", type=str, default=None, help="Optional path to conditional Wan2.1 VAE checkpoint")
    parser.add_argument("--device", type=str, default="cuda", help="Target PyTorch execution device (e.g. cuda, cpu)")
    parser.add_argument(
        "--mode",
        choices=VALID_RUN_MODES,
        default=None,
        help=(
            "Interpolation run mode: 'ldfvfi' (real diffusion model), "
            "'blend' (fast CPU linear frame blending), or "
            "'mock' (SkipConcatSession with mock model on CPU). Defaults to 'ldfvfi'."
        ),
    )
    parser.add_argument(
        "--mock",
        action="store_true",
        help="Shorthand for --mode mock (run with mock model on CPU)",
    )
    parser.add_argument("--workers", type=int, default=2, help="Number of gRPC worker threads")
    return parser


def resolve_run_mode(args: argparse.Namespace) -> str:
    if args.mock and args.mode not in (None, "mock"):
        raise ValueError(f"Cannot combine --mock with --mode {args.mode}")
    if args.mock:
        return "mock"
    return args.mode or "ldfvfi"


def serve(args: Optional[argparse.Namespace] = None) -> None:
    if args is None:
        args = build_parser().parse_args()

    mode = resolve_run_mode(args)

    # 1. Initialize model holder
    model_holder: Optional[ModelHolder] = None
    if mode == "blend":
        logger.info("Running in CPU linear-blend mode (no model weights loaded)")
    elif mode == "mock":
        logger.info("Initializing mock model holder on CPU")
        model_holder = create_mock_model_holder()
    else:
        dtype = resolve_default_dtype(args.device)
        logger.info(
            f"Loading LDF-VFI model from '{args.model_dir}' onto device '{args.device}' (dtype={dtype})"
        )
        model = load_ldfvfi_model(
            model_dir=args.model_dir,
            config_path=args.config_path,
            vae_path=args.vae_path,
            device=args.device,
            dtype=dtype,
        )
        model_holder = ModelHolder(model=model, device=args.device, dtype=dtype)

    # 2. Instantiate servicer and gRPC server
    servicer = LdfVfiService(model_holder=model_holder, mode=mode)
    server = grpc.server(futures.ThreadPoolExecutor(max_workers=args.workers))
    add_LdfVfiServiceServicer_to_server(servicer, server)

    # 3. Bind listeners
    bound_endpoints = []
    if args.uds:
        uds_path = args.uds.removeprefix("unix://").removeprefix("unix:")
        if os.path.exists(uds_path):
            try:
                os.unlink(uds_path)
            except OSError as e:
                logger.warning(f"Failed to unlink existing socket file '{uds_path}': {e}")
        server.add_insecure_port(f"unix://{uds_path}")
        bound_endpoints.append(f"unix://{uds_path}")

    if args.port or not args.uds:
        server.add_insecure_port(f"0.0.0.0:{args.port}")
        bound_endpoints.append(f"0.0.0.0:{args.port}")

    # 4. Signal handling
    stop_event = threading.Event()

    def handle_signal(signum, frame):
        sig_name = signal.Signals(signum).name
        logger.info(f"Received signal {sig_name}, initiating graceful shutdown...")
        stop_event.set()

    signal.signal(signal.SIGINT, handle_signal)
    signal.signal(signal.SIGTERM, handle_signal)

    # 5. Start server
    server.start()
    logger.info(f"LDF-VFI daemon listening on {', '.join(bound_endpoints)}")

    # 6. Wait for shutdown signal
    stop_event.wait()

    # 7. Graceful teardown
    logger.info("Shutting down daemon...")
    servicer.reset()
    server.stop(grace=3.0).wait()

    if args.uds:
        uds_path = args.uds.removeprefix("unix://").removeprefix("unix:")
        if os.path.exists(uds_path):
            try:
                os.unlink(uds_path)
            except OSError:
                pass

    logger.info("LDF-VFI daemon stopped cleanly.")


def main() -> None:
    serve()


if __name__ == "__main__":
    main()
