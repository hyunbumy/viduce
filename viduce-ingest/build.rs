use std::path::PathBuf;

fn main() -> Result<(), Box<dyn std::error::Error>> {
    // TODO: Don't hardcode this. Derive it from CARGO_MANIFEST_DIR (or an env
    // var) so it works outside the /usr/src/viduce container layout.
    let lib_dir = "/usr/src/viduce/viduce-engine/build/lib";
    println!("cargo:rustc-link-search=native={lib_dir}");
    // Embed an rpath so the dynamic loader finds libengine_api.so at runtime
    // without needing LD_LIBRARY_PATH.
    println!("cargo:rustc-link-arg=-Wl,-rpath,{lib_dir}");

    // EngineService client stubs, generated from the repo-root protocol/proto/
    // tree shared with the C++ engine. Requires `protoc` on PATH.
    let proto_root = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../protocol/proto");
    // tonic-prost-build doesn't emit rerun-if-changed for protos, so register the
    // whole tree (including imports) to regenerate when any proto changes.
    println!("cargo:rerun-if-changed={}", proto_root.display());
    let engine_service_proto = proto_root.join("engine/v1/engine_service.proto");
    tonic_prost_build::configure()
        .build_server(false)
        .compile_protos(&[engine_service_proto], &[proto_root])?;

    // Rust definition of the ingest -> engine frame header, generated from the
    // repo-root protocol/wire/ tree shared with the C++ engine. Requires
    // libclang.
    let frame_header =
        PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../protocol/wire/ingest/frame_header.h");
    println!("cargo:rerun-if-changed={}", frame_header.display());
    bindgen::Builder::default()
        .header(frame_header.to_str().ok_or("non-UTF-8 header path")?)
        .allowlist_type("viduce_frame_header")
        .allowlist_var("VIDUCE_FRAME_.*")
        .parse_callbacks(Box::new(ZerocopyDerives))
        .generate()?
        .write_to_file(PathBuf::from(std::env::var("OUT_DIR")?).join("frame_header.rs"))?;

    Ok(())
}

/// Derives zerocopy traits on the generated header so it can be written to
/// the socket as bytes without `unsafe`.
#[derive(Debug)]
struct ZerocopyDerives;

impl bindgen::callbacks::ParseCallbacks for ZerocopyDerives {
    fn add_derives(&self, info: &bindgen::callbacks::DeriveInfo<'_>) -> Vec<String> {
        if info.name == "viduce_frame_header" {
            vec![
                "zerocopy::FromBytes".into(),
                "zerocopy::IntoBytes".into(),
                "zerocopy::Immutable".into(),
                "zerocopy::KnownLayout".into(),
            ]
        } else {
            vec![]
        }
    }
}
