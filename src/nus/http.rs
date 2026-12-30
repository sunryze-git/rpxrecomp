//! Downloads over plain HTTP, all that Nintendo's update server speaks. What arrives is checked with the
//! signed title metadata.

use std::io::{self, BufRead, BufReader, Read, Write};
use std::net::{TcpStream, ToSocketAddrs};
use std::time::Duration;

const TIMEOUT: Duration = Duration::from_secs(30);
/// The most that the answer's headers can take.
const HEADERS: u64 = 1 << 16;

/// `http://<host>[:<port>][/<path>]`.
pub struct Server {
    host: String,
    path: String,
}

pub enum Failure {
    /// The server does not have it.
    Missing,
    /// Trying again can help.
    Broken(String),
}

impl Server {
    pub fn new(url: &str) -> Result<Server, String> {
        let rest = url.strip_prefix("http://");
        let (host, path) = rest
            .map(|rest| rest.split_once('/').unwrap_or((rest, "")))
            .filter(|(host, _)| !host.is_empty())
            .filter(|_| url.bytes().all(|b| b.is_ascii_graphic()))
            .ok_or_else(|| format!("{url}: expected http://<host>[:<port>][/<path>]"))?;
        Ok(Server {
            host: host.into(),
            path: path.trim_end_matches('/').into(),
        })
    }

    fn connect(&self) -> io::Result<TcpStream> {
        let addresses = if self.host.contains(':') {
            self.host.to_socket_addrs()?
        } else {
            (self.host.as_str(), 80).to_socket_addrs()?
        };
        let mut error = io::Error::other("no address");
        for address in addresses {
            match TcpStream::connect_timeout(&address, TIMEOUT) {
                Ok(stream) => return Ok(stream),
                Err(e) => error = e,
            }
        }
        Err(error)
    }

    /// The file's size and what reads it.
    pub fn get(&self, file: &str) -> Result<(u64, impl Read + use<>), Failure> {
        let failed = |e: io::Error| Failure::Broken(format!("{}: {e}", self.host));
        let refused = |why: &str| Failure::Broken(format!("{}/{file}: {why}", self.host));
        let mut stream = self.connect().map_err(failed)?;
        stream.set_read_timeout(Some(TIMEOUT)).map_err(failed)?;
        stream.set_write_timeout(Some(TIMEOUT)).map_err(failed)?;
        let slash = if self.path.is_empty() { "" } else { "/" };
        let request = format!(
            "GET {slash}{}/{file} HTTP/1.1\r\nHost: {}\r\nConnection: close\r\n\r\n",
            self.path, self.host
        );
        stream.write_all(request.as_bytes()).map_err(failed)?;

        let mut answer = BufReader::new(stream).take(HEADERS);
        let mut line = String::new();
        answer.read_line(&mut line).map_err(failed)?;
        let status = line.split(' ').nth(1).unwrap_or_default().to_owned();
        let mut length = None;
        loop {
            line.clear();
            if answer.read_line(&mut line).map_err(failed)? == 0 {
                return Err(refused("the answer was cut off"));
            }
            if line.trim_end().is_empty() {
                break;
            }
            if let Some((name, value)) = line.split_once(':')
                && name.eq_ignore_ascii_case("content-length")
            {
                length = value.trim().parse().ok();
            }
        }
        match status.as_str() {
            "200" => {}
            "403" | "404" => return Err(Failure::Missing),
            _ => return Err(refused(&format!("the server answered {status}"))),
        }
        let length = length.ok_or_else(|| refused("the server gave no size"))?;
        answer.set_limit(length);
        Ok((length, answer))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn server_addresses() {
        for (url, host, path) in [
            ("http://a.b/c/d/", "a.b", "c/d"),
            ("http://a.b", "a.b", ""),
            ("http://127.0.0.1:8080/x", "127.0.0.1:8080", "x"),
        ] {
            let server = Server::new(url).unwrap();
            assert_eq!((server.host.as_str(), server.path.as_str()), (host, path));
        }
        for url in [
            "a.b/c",
            "https://a.b",
            "http://",
            "http:///x",
            "http://a/b c",
        ] {
            assert!(Server::new(url).is_err(), "{url}");
        }
    }
}
