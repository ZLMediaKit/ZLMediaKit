//! Track identity and codec parameters, independent of the transport.

use crate::frame::{CodecId, Frame, TrackType};

pub trait CodecInfo {
    fn codec_id(&self) -> CodecId;
    fn index(&self) -> i32;
    fn codec_name(&self) -> &'static str {
        self.codec_id().name()
    }
    fn track_type(&self) -> TrackType {
        self.codec_id().track_type()
    }
}

impl CodecInfo for Frame {
    fn codec_id(&self) -> CodecId {
        self.codec
    }
    fn index(&self) -> i32 {
        self.index
    }
}

#[derive(Debug, Clone, PartialEq)]
pub enum TrackParams {
    Video {
        width: u32,
        height: u32,
        fps: f32,
    },
    Audio {
        sample_rate: u32,
        channels: u8,
        sample_bits: u8,
    },
    Unknown,
}

#[derive(Debug, Clone, PartialEq)]
pub struct Track {
    pub codec: CodecId,
    pub index: i32,
    pub bit_rate: u32,
    pub params: TrackParams,
    pub extra_data: Vec<u8>,
    config: Vec<Frame>,
}

impl CodecInfo for Track {
    fn codec_id(&self) -> CodecId {
        self.codec
    }
    fn index(&self) -> i32 {
        self.index
    }
}

impl Track {
    pub fn new(codec: CodecId) -> Self {
        let params = match codec {
            CodecId::Opus => TrackParams::Audio {
                sample_rate: 48_000,
                channels: 2,
                sample_bits: 16,
            },
            CodecId::G711A | CodecId::G711U => TrackParams::Audio {
                sample_rate: 8000,
                channels: 1,
                sample_bits: 16,
            },
            _ => TrackParams::Unknown,
        };
        Self {
            codec,
            index: codec.track_type() as i32,
            bit_rate: 0,
            params,
            extra_data: Vec::new(),
            config: Vec::new(),
        }
    }

    /// Keep at most one frame of each parameter-set type, in VPS/SPS/PPS order.
    pub fn update_config(&mut self, frame: Frame) -> bool {
        if frame.codec != self.codec || !frame.config_frame() {
            return false;
        }
        match self
            .config
            .binary_search_by_key(&frame.nal_type(), Frame::nal_type)
        {
            Ok(i) => self.config[i] = frame,
            Err(i) => self.config.insert(i, frame),
        }
        true
    }

    pub fn config_frames(&self) -> &[Frame] {
        &self.config
    }

    pub fn ready(&self) -> bool {
        match self.codec {
            CodecId::Invalid => false,
            CodecId::H264 => self.config.len() == 2,
            CodecId::H265 => self.config.len() == 3,
            CodecId::Aac => !self.extra_data.is_empty(),
            _ => true,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn codec_map_and_track_defaults() {
        for (id, name) in [
            "H264",
            "H265",
            "mpeg4-generic",
            "PCMA",
            "PCMU",
            "opus",
            "L16",
            "VP8",
            "VP9",
            "AV1",
            "JPEG",
            "H266",
            "MP2T",
            "MPEG",
            "MP3",
            "ADPCM",
            "SVACV",
            "SVACA",
            "G722",
            "G723",
            "G728",
            "G729",
            "MPV",
            "MPA",
        ]
        .iter()
        .enumerate()
        {
            let codec = CodecId::from_name(&name.to_ascii_lowercase());
            assert_eq!(codec as usize, id);
            assert_eq!(codec.name(), *name);
            let track = Track::new(codec);
            assert_eq!(track.index(), codec.track_type() as i32);
        }
        assert_eq!(CodecId::from_name("unknown"), CodecId::Invalid);
        let mut aac = Track::new(CodecId::Aac);
        assert_eq!(aac.track_type(), TrackType::Audio);
        assert!(!aac.ready());
        aac.extra_data.extend_from_slice(&[0x12, 0x10]);
        assert!(aac.ready());
    }

    #[test]
    fn config_replacement_and_order() {
        let mut track = Track::new(CodecId::H265);
        assert!(!track.update_config(Frame::new(CodecId::H264, vec![0x67], 0)));
        for header in [0x44, 0x42, 0x44, 0x40] {
            assert!(!track.ready());
            assert!(track.update_config(Frame::new(CodecId::H265, vec![header, 1], 0)));
        }
        assert!(track.ready());
        assert_eq!(
            track
                .config_frames()
                .iter()
                .map(|f| f.data[0])
                .collect::<Vec<_>>(),
            [0x40, 0x42, 0x44]
        );
    }
}
