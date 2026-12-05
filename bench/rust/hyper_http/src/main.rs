// hyper as the HTTP rival of bench/run.sh (plans/http.md): usage `hyper_http port [workers] [tls] [h2]`.
// http1 (pipeline_flush(true) like TechEmpower's hyper) or, with the last argument "h2" (ONLY=h2, plans/http2.md),
// http2 only: h2c prior knowledge without tls, ALPN h2 with it. current_thread runtime (one thread; workers is
// accepted for the common launch line). tls: tokio-rustls with tls_cfg::server_config(), the
// configuration of every Rust TLS server of the bench.
// GET / -> "Hello, World!" (13 B), GET /4k -> 4096 B, both text/plain; else 404. hyper adds Content-Length and Date.
use std::convert::Infallible;
use std::sync::Arc;
use bytes::Bytes;
use http_body_util::Full;
use hyper::server::conn::{http1, http2};
use hyper::service::service_fn;
use hyper::{header, Request, Response, StatusCode};
use hyper_util::rt::{TokioExecutor, TokioIo};
use tokio::net::TcpListener;
use tokio_rustls::TlsAcceptor;

static BIG: [u8; 4096] = [b'x'; 4096];

async fn handle(req: Request<hyper::body::Incoming>) -> Result<Response<Full<Bytes>>, Infallible> {
    let (status, body) = match req.uri().path() {
        "/" => (StatusCode::OK, Bytes::from_static(b"Hello, World!")),
        "/4k" => (StatusCode::OK, Bytes::from_static(&BIG)),
        _ => (StatusCode::NOT_FOUND, Bytes::from_static(b"Not Found\n")),
    };
    let mut r = Response::new(Full::new(body));
    *r.status_mut() = status;
    r.headers_mut().insert(header::CONTENT_TYPE, header::HeaderValue::from_static("text/plain"));
    Ok(r)
}

fn main() -> std::io::Result<()> {
    let a: Vec<String> = std::env::args().collect();
    let flags = a.get(3..).unwrap_or(&[]);
    if a.len() < 2 || flags.iter().any(|f| f != "tls" && f != "h2") || flags.len() > 2 {
        eprintln!("usage: {} port [workers] [tls] [h2]", a[0]);
        std::process::exit(2);
    }
    let port: u16 = a[1].parse().expect("port");
    let h2 = flags.iter().any(|f| f == "h2");
    let acceptor = flags.iter().any(|f| f == "tls").then(|| {
        let mut cfg = (*tls_cfg::server_config()).clone();
        if h2 {
            cfg.alpn_protocols = vec![b"h2".to_vec()]; // h2 only: h2load offers h2 (and http/1.1 with --h1, never in these cells)
        }
        TlsAcceptor::from(Arc::new(cfg))
    });
    let nodelay = tls_cfg::nodelay();
    let rt = tokio::runtime::Builder::new_current_thread().enable_all().build()?;
    rt.block_on(async {
        let l = TcpListener::bind(("127.0.0.1", port)).await?;
        loop {
            let (s, _) = l.accept().await?;
            s.set_nodelay(nodelay)?;
            let acceptor = acceptor.clone();
            tokio::spawn(async move {
                // a fresh service per connection; every arm serves the same `handle`
                macro_rules! serve {
                    ($io:expr) => {
                        if h2 {
                            let _ = http2::Builder::new(TokioExecutor::new()).serve_connection(TokioIo::new($io), service_fn(handle)).await;
                        } else {
                            let mut b = http1::Builder::new();
                            b.pipeline_flush(true);
                            let _ = b.serve_connection(TokioIo::new($io), service_fn(handle)).await;
                        }
                    };
                }
                match acceptor {
                    None => serve!(s),
                    Some(t) => match t.accept(s).await {
                        Ok(s) => serve!(s),
                        Err(_) => return,
                    },
                }
            });
        }
    })
}
