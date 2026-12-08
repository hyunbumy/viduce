use libc::c_int;
use std::io::Write;
use std::os::unix::net::UnixStream;
use std::time::Duration;
use zerocopy::IntoBytes;

mod engine_proto;
mod frame_header;

// IMPORTANT: Make sure to set the LD_LIBRARY_PATH correctly to locate the
// dynamic lib.
#[link(name = "engine_api")]
unsafe extern "C" {
    fn ReceiveFrame(data: *const u8, size: usize) -> c_int;
}

fn process(uds: &mut UnixStream, frame: moq_mux::container::Frame) -> anyhow::Result<()> {
    tracing::info!(
        timestamp = ?frame.timestamp,
        keyframe = frame.keyframe,
        bytes = frame.payload.len(),
        "received frame"
    );

    let header = frame_header::FrameHeader::new(
        frame.payload.len() as u32,
        frame_header::HeaderFlags {
            is_keyframe: frame.keyframe,
        },
        frame.timestamp.as_millis() as u64,
    );

    uds.write_all(header.to_wire().as_bytes())?;
    uds.write_all(&frame.payload)?;

    Ok(())
}

#[tokio::main]
async fn main() -> anyhow::Result<()> {
    moq_native::Log::new(tracing::Level::DEBUG).init()?;

    // Connect to Engine client
    let mut engine_client =
        engine_proto::engine_service_client::EngineServiceClient::connect("http://localhost:50051")
            .await?;
    let request = tonic::Request::new(engine_proto::CreateSessionRequest {});
    let response = engine_client.create_session(request).await?.into_inner();
    tracing::info!("engine session created: {:?}", response);

    // Init Unix Domain Socket. The engine listens on it once CreateSession
    // returns.
    let uds_path = response
        .socket_path
        .ok_or_else(|| anyhow::anyhow!("engine returned no socket path"))?;
    let mut uds = UnixStream::connect(&uds_path)?;

    // Set up MoQ
    let origin_producer = moq_net::Origin::random().produce();
    let client = moq_native::ClientConfig::default().init()?;

    let url = url::Url::parse("http://relay:4443").unwrap();

    // Establish a WebTransport/QUIC connection and MoQ handshake.
    // "I'm going to consume with this origin's producer"
    let session = client
        .with_consume(origin_producer.clone())
        .connect(url)
        .await?;

    // Wait for announcement
    // "Consume this origin's produced broadcast"
    let (path, broadcast) = origin_producer
        .consume()
        .announced()
        .await
        .ok_or_else(|| anyhow::anyhow!("origin closed"))?;
    let broadcast = broadcast.ok_or_else(|| anyhow::anyhow!("broadcast unannounced: {path}"))?;
    tracing::info!(%path, "broadcast announced");

    // // Read the catalog to discover available tracks.
    let catalog_track = broadcast.subscribe_track(&hang::Catalog::default_track())?;
    let mut catalog: moq_mux::catalog::hang::Consumer =
        moq_mux::catalog::hang::Consumer::new(catalog_track);

    // This will return empty catalog if the producer just started the broadcast.
    let info = catalog
        .next()
        .await?
        .ok_or_else(|| anyhow::anyhow!("no catalog"))?;

    let info_clone = info.clone();
    let catalog = hang::Catalog {
        video: info_clone.video,
        audio: info_clone.audio,
    };
    let catalog_str = catalog.to_string()?;
    tracing::info!("catalog: {catalog_str}");

    // // Find the first video track.
    let (name, config) = info
        .video
        .renditions
        .iter()
        .next()
        .ok_or_else(|| anyhow::anyhow!("no video renditions"))?;

    tracing::info!(
        %name,
        codec = %config.codec,
        width = ?config.coded_width,
        height = ?config.coded_height,
        "subscribing to video track"
    );

    // Subscribe to the video track.
    let video_track = moq_net::Track {
        name: name.clone(),
        priority: 1,
    };

    let video_consumer = broadcast.subscribe_track(&video_track)?;
    let mut ordered = moq_mux::container::Consumer::new(
        video_consumer,
        moq_mux::catalog::hang::Container::Legacy,
    )
    .with_latency(Duration::from_millis(500));

    // Read frames in latency-bounded presentation order.
    loop {
        match ordered.read().await {
            Ok(Some(frame)) => {
                process(&mut uds, frame)?;
            }
            Ok(None) => {
                tracing::info!("track closed");
                break;
            }
            Err(e) => {
                tracing::error!(error = ?e, "error reading frame");
                break;
            }
        }
    }

    // Wait until the session is closed.
    // session.closed().await.map_err(Into::<anyhow::Error>::into)?;

    Ok(())
}
