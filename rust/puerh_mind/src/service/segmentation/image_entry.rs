//! The image entry of the segmentation engine (SM3.C plan, decision C7; SM3.D plan, section 5.1;
//! issue #1647).
//!
//! An image entry holds what the engine knows about one image: the image size and pixels, and the
//! results that the engine computes from them. The sessions and the cache entry of one image
//! share one entry through `Arc`. The session start stores only the pixels. Each result is
//! computed at the first request that needs it and stays until the entry is dropped:
//!
//! - the encoded image: the encoder input and the image embedding (SM3.B), for the decoder, the
//!   people and sky head, and the sky head;
//! - the People list: the head output and one crop image per listed person (SM3.D decisions E4
//!   and E5), with one alpha slot per person;
//! - the Sky result (SM3.E), Subject alpha (C8), and six portrait probabilities per pixel.
//!
//! So Subject and Background run S3OD on the pixels without the encoder, and a cached image keeps
//! every result for a later session of the same key. The entry lifetime ends at the latest with an
//! unload or a model change, so a result never outlives the image or the model set that made it.
//!
//! Each result has its own mutex. The engine holds that mutex while it computes the result, so
//! two requests on one image compute it once. A failed computation stores nothing. The People list
//! and the Sky result read the encoded image while they hold their own mutex; no other result
//! mutex is taken while another one is held, so the order People or Sky, then encoded image, has
//! no cycle.

use std::sync::{Arc, Mutex};

use super::backend::ImageFeatures;
use super::task_masks::portrait::PortraitProbabilities;
use super::task_masks::{PersonBox, PixelRect, SubjectAlpha, SubjectInputImage};
use super::tensor::TensorF32;

/// The encoder input and output of one image.
pub struct EncodedImage {
    /// The encoder input ([1, 3, 1024, 1024], 12 MB), the second input of the sky head.
    pub encoder_input: TensorF32,
    pub features: Arc<dyn ImageFeatures>,
}

/// Sky result of one image (SM3.E plan).
#[derive(Debug, Clone, PartialEq)]
pub struct SkyResult {
    /// The sky share of the alpha and the "sky found" share.
    pub presence: f32,
    pub presence_threshold: f32,
    /// The sky head alpha in [0, 1] on the image stretched to 1024 x 1024, row-major; `None` when
    /// no sky is found.
    pub alpha: Option<Vec<f32>>,
    /// The "not found" text; empty when the mask exists.
    pub message: String,
}

/// One entry of the People list and its crop (SM3.D decisions E3 and E4).
#[derive(Debug, Clone, PartialEq)]
pub struct PersonCrop {
    pub person: PersonBox,
    /// The crop rectangle on the session image.
    pub rect: PixelRect,
    /// The crop pixels, resized to a long edge of 1024 when the crop is larger.
    pub image: SubjectInputImage,
}

/// The People list of one image (SM3.D plan, section 2.3, steps 1 and 2).
#[derive(Debug, Clone, PartialEq)]
pub struct PeopleList {
    pub presence: f32,
    pub presence_threshold: f32,
    /// The listed people in the list order (C3); empty when no people are found.
    pub persons: Vec<PersonCrop>,
    /// The "not found" text; empty when the list has people.
    pub message: String,
}

/// A result slot of an image entry: empty until the first successful computation.
pub type ResultSlot<T> = Mutex<Option<Arc<T>>>;

/// The People list of an image and the S3OD alpha slot of each listed person, in the order of
/// `list.persons`.
pub struct PeopleResult {
    pub list: PeopleList,
    pub person_alphas: Vec<ResultSlot<SubjectAlpha>>,
}

impl PeopleResult {
    pub fn new(list: PeopleList) -> Self {
        let person_alphas = list.persons.iter().map(|_| Mutex::new(None)).collect();
        Self {
            list,
            person_alphas,
        }
    }
}

/// See the module documentation.
pub struct ImageEntry {
    /// Size of the session image: the size that the person crop rectangles and the mask boxes
    /// refer to.
    pub width: usize,
    pub height: usize,
    /// The session image, row-major RGB8. The encoder input, the S3OD input, and the person crops
    /// are made from it.
    pub rgb8: Vec<u8>,
    pub encoded: ResultSlot<EncodedImage>,
    pub people: ResultSlot<PeopleResult>,
    pub sky: ResultSlot<SkyResult>,
    pub subject: ResultSlot<SubjectAlpha>,
    pub portrait: ResultSlot<PortraitProbabilities>,
}

impl ImageEntry {
    pub fn new(width: usize, height: usize, rgb8: Vec<u8>) -> Self {
        Self {
            width,
            height,
            rgb8,
            encoded: Mutex::new(None),
            people: Mutex::new(None),
            sky: Mutex::new(None),
            subject: Mutex::new(None),
            portrait: Mutex::new(None),
        }
    }
}
