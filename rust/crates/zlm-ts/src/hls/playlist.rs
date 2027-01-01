use std::fmt;

#[derive(Debug, PartialEq, Eq)]
pub enum PlaylistError {
    MissingHeader,
    MissingUri,
    InvalidBandwidth,
    NestedMaster,
}

impl fmt::Display for PlaylistError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(match self {
            Self::MissingHeader => "missing #EXTM3U header",
            Self::MissingUri => "missing variant URI after #EXT-X-STREAM-INF",
            Self::InvalidBandwidth => "missing or invalid variant bandwidth",
            Self::NestedMaster => "nested master playlist not allowed",
        })
    }
}

impl std::error::Error for PlaylistError {}

/// Use one parser per playback. A master may point only to a media playlist.
#[derive(Default)]
pub struct HlsPlaylistParser {
    followed_master: bool,
}

impl HlsPlaylistParser {
    /// Return the highest-bandwidth child URL to fetch, or None for media.
    pub fn parse(&mut self, url: &str, text: &str) -> Result<Option<String>, PlaylistError> {
        let mut lines = text.lines().map(str::trim).filter(|line| !line.is_empty());
        if lines.next() != Some("#EXTM3U") {
            return Err(PlaylistError::MissingHeader);
        }
        let mut selected = None;
        while let Some(line) = lines.next() {
            let Some(attrs) = line.strip_prefix("#EXT-X-STREAM-INF:") else {
                continue;
            };
            if self.followed_master {
                return Err(PlaylistError::NestedMaster);
            }
            let uri = lines
                .next()
                .filter(|s| !s.starts_with('#'))
                .ok_or(PlaylistError::MissingUri)?;
            // Quoted attributes such as CODECS can themselves contain commas.
            let bandwidth = attrs
                .split('"')
                .step_by(2)
                .flat_map(|part| part.split(','))
                .find_map(|field| field.trim().strip_prefix("BANDWIDTH="))
                .and_then(|value| value.parse::<u64>().ok())
                .ok_or(PlaylistError::InvalidBandwidth)?;
            if selected.is_none_or(|(best, _)| bandwidth > best) {
                selected = Some((bandwidth, uri));
            }
        }
        let Some((_, uri)) = selected else {
            return Ok(None);
        };
        self.followed_master = true;
        Ok(Some(resolve_uri(url, uri)))
    }
}

fn resolve_uri(base: &str, uri: &str) -> String {
    if uri.split(['/', '?', '#']).next().unwrap().contains(':') {
        return uri.to_owned();
    }
    let base = base.split(['?', '#']).next().unwrap();
    let (origin, path) = if let Some((scheme, rest)) = base.split_once("://") {
        if uri.starts_with("//") {
            return format!("{scheme}:{uri}");
        }
        base.split_at(base.len() - rest.len() + rest.find('/').unwrap_or(rest.len()))
    } else {
        ("", base)
    };
    if uri.starts_with(['?', '#']) {
        return format!("{base}{uri}");
    }
    let (relative, suffix) = uri.split_at(uri.find(['?', '#']).unwrap_or(uri.len()));
    let directory = if relative.starts_with('/') {
        ""
    } else {
        path.rsplit_once('/').map_or("", |(dir, _)| dir)
    };
    let mut parts = Vec::new();
    for part in directory.split('/').chain(relative.split('/')) {
        match part {
            "" | "." => (),
            ".." => {
                parts.pop();
            }
            _ => parts.push(part),
        }
    }
    let slash = if origin.is_empty() && !path.starts_with('/') && !relative.starts_with('/') {
        ""
    } else {
        "/"
    };
    format!("{origin}{slash}{}{suffix}", parts.join("/"))
}
