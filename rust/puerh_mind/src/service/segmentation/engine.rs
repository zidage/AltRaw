//! Segmentation engine: the loaded model set, the segmentation sessions, and the image embedding
//! cache.
//!
//! The engine owns the model set that a load request checks, one image entry per session
//! ([`super::image_entry`]), and the image embedding cache of the SM3.B plan (decisions B1, B2,
//! B6). It runs the models only through the backend traits ([`super::backend`]), so it is the same
//! on every platform. Load and unload take the write lock of the model set; start, decode, and
//! task requests hold its read lock for the whole model load and run, so an unload waits for
//! running calls and then ends the sessions and clears the cache. Each model has its own mutex:
//! one load or call per model at a time. The engine never holds the session lock and the cache
//! lock at the same time.
//!
//! A load request checks the model set and loads no model. Each model loads at the first request
//! that needs it (issue #1647): Subject and Background need only S3OD; a point or box prompt
//! needs the encoder and the decoder; Sky needs the encoder and the sky head; People needs the
//! encoder, the people and sky head, and S3OD. So the first mask does not wait for models that it
//! does not use. Portrait tasks share one Selfie Multiclass run directly on the image pixels.
//!
//! The task masks (SM3.C, SM3.D, and SM3.E plans) run the people and sky head, the decoder, S3OD,
//! and the sky head with the rules of [`super::task_masks`] and keep their results in the image
//! entry. The encoder runs at the first request of an image that needs the image embedding; the
//! people and sky head runs at the first People or Person request and makes the People list and
//! the person crops (SM3.D decision E5); the sky head runs at the first Sky request, on every
//! backend (SM3.E plan; Core ML since issue #538).

use std::collections::HashMap;
use std::fmt;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex, RwLock};
use std::time::Instant;

use tracing::info;

use super::backend::{
    DecoderPrompt, HeadOutput, ImageFeatures, PortraitModel, SegmentationBackend,
    SegmentationBackendFactory, SegmentationDecoder, SegmentationEncoder, SegmentationHead,
    SegmentationModelRole, SkyHeadModel, SubjectModel,
};
use super::image_embedding_cache::ImageEmbeddingCache;
use super::image_entry::{
    EncodedImage, ImageEntry, PeopleList, PeopleResult, PersonCrop, ResultSlot, SkyResult,
};
use super::model_set::{
    HEAD_THRESHOLDS_FILE, MASK_INPUT_SHAPE, MAX_IMAGE_EDGE, MODEL_SET_FILE, MODEL_SET_ID,
    MODEL_SET_MAXIMUM_VERSION, MODEL_SET_MINIMUM_VERSION, ModelSet, PORTRAIT_SIZE, SKY_ALPHA_SIZE,
    model_set_from_json,
};
use super::sam2::{self, DecodedMasks, SegmentationPrompt};
use super::task_masks::portrait::{self, PortraitProbabilities, PortraitTask};
use super::task_masks::{self, HeadThresholds, SubjectAlpha, SubjectInputImage};
use super::tensor::TensorF32;

/// Largest number of sessions at one time. The tool keeps one session; a few more cover a host
/// that starts the next image before it ends the previous one.
pub const MAX_SESSIONS: usize = 4;
/// Largest number of cached image embeddings (SM3.B decision B2; about 16 MB each).
pub const IMAGE_EMBEDDING_CACHE_CAPACITY: usize = 4;
/// Largest length of an image key in bytes.
pub const MAX_IMAGE_KEY_BYTES: usize = 256;

/// Failure of an engine operation. The text is the real error for the host.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum SegmentationError {
    /// The models are not loaded, or a model file does not load.
    ModelNotReady(String),
    /// A request value fails validation.
    InvalidInput(String),
    /// The named session does not exist.
    SessionNotFound(String),
    /// A start request without pixels names an image key that the cache does not hold.
    ImageNotCached(String),
    /// A model run failed.
    Inference(String),
}

impl fmt::Display for SegmentationError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::ModelNotReady(message)
            | Self::InvalidInput(message)
            | Self::SessionNotFound(message)
            | Self::ImageNotCached(message)
            | Self::Inference(message) => f.write_str(message),
        }
    }
}

impl std::error::Error for SegmentationError {}

/// An RGB8 image of a start request: row-major, 3 bytes per pixel.
#[derive(Debug, Clone, Copy)]
pub struct RgbImageView<'a> {
    pub width: u32,
    pub height: u32,
    pub rgb8: &'a [u8],
}

/// A start request (SM3.B plan section 2.1). At least one of `image` and `image_key` is set.
#[derive(Debug, Clone, Copy, Default)]
pub struct StartSessionRequest<'a> {
    /// The pixels; `None` starts from the cache only.
    pub image: Option<RgbImageView<'a>>,
    /// The opaque key of the image content; empty: the session is not cached.
    pub image_key: &'a str,
}

/// Residency of one loaded model.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ModelResidency {
    pub role: SegmentationModelRole,
    pub device: String,
    pub load_ms: u64,
}

/// Engine state for status reports.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SegmentationStatus {
    pub loaded: bool,
    pub model_set_id: &'static str,
    pub model_directory: String,
    pub device: String,
    pub backend: String,
    pub models: Vec<ModelResidency>,
    pub session_count: usize,
    pub cached_image_count: usize,
}

/// A started session.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct StartedSession {
    pub model_set_id: &'static str,
    pub session_id: String,
    /// Time of the start in the engine (the copy of the pixels; no model runs); 0 for a cache
    /// hit.
    pub start_ms: u64,
    /// True when the session uses a cached image embedding.
    pub from_cache: bool,
    /// Size of the image entry of the session (SM5 decision M14): the size of the pixels for a new
    /// image, and the size of the cached entry for a cache hit.
    pub image_width: u32,
    pub image_height: u32,
}

/// The masks of one decode request.
#[derive(Debug, Clone, PartialEq)]
pub struct DecodeResult {
    pub model_set_id: &'static str,
    pub masks: DecodedMasks,
    /// Time of the model work of this request: the model loads and the image encoding that it
    /// needs, and the decoder run.
    pub decoder_ms: u64,
}

/// A task mask (SM3.C plan, section 2.1; SM3.D plan, section 2.1).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SegmentationTask {
    Subject,
    Background,
    Sky,
    People,
    /// The S3OD alpha of the crop of one person of the People list (SM3.D decision E2).
    Person,
    Portrait(PortraitTask),
}

/// A task request: the task and, for `Person` only, the index into the People list (SM3.D
/// decision E11).
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct TaskRequest {
    pub task: SegmentationTask,
    pub person_index: Option<u32>,
}

/// A normalized rectangle of the session image (x0, y0, x1, y1 in [0, 1]).
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct MaskBox {
    pub x0: f32,
    pub y0: f32,
    pub x1: f32,
    pub y1: f32,
}

impl MaskBox {
    /// The whole session image.
    pub const FULL_IMAGE: MaskBox = MaskBox {
        x0: 0.0,
        y0: 0.0,
        x1: 1.0,
        y1: 1.0,
    };
}

/// The values of a task mask, row-major.
#[derive(Debug, Clone, PartialEq)]
pub enum TaskMaskValues {
    /// Subject, Background, People, and Person: S3OD alpha in [0, 1] on the unpadded S3OD grid;
    /// inside where >= 0.5. The grid covers `mask_box` of the session image (SM3.D decision E10):
    /// the whole image, or the crop rectangle of a person. Sky: the sky head alpha on the
    /// 1024 x 1024 grid of the stretched image. Portrait tasks cover the whole image at 256 x 256.
    Alpha { values: Vec<f32>, mask_box: MaskBox },
}

/// The mask of a task result.
#[derive(Debug, Clone, PartialEq)]
pub struct TaskMask {
    pub width: u32,
    pub height: u32,
    pub values: TaskMaskValues,
}

/// One entry of the People list of a task result: the normalized box, clipped to the image, the
/// score, and the share of the box in the Subject alpha (SM3.D decision E8). `subject_fraction` is
/// 0 and `in_subject` false while the image has no Subject alpha (a Person request before any
/// Subject, Background, or People request).
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct PersonListEntry {
    pub x0: f32,
    pub y0: f32,
    pub x1: f32,
    pub y1: f32,
    pub score: f32,
    pub subject_fraction: f32,
    pub in_subject: bool,
}

/// The result of a task request (SM3.C plan, section 2.2; SM3.D plan, section 2.2). `mask` is
/// `None` exactly when the task finds nothing; `message` then says why.
#[derive(Debug, Clone, PartialEq, Default)]
pub struct TaskResult {
    pub model_set_id: &'static str,
    pub mask: Option<TaskMask>,
    pub message: String,
    pub presence: f32,
    pub presence_threshold: f32,
    /// People and Person: the full People list.
    pub people: Vec<PersonListEntry>,
    /// Subject, Background, People: the S3OD IoU score of the photo run; Person: of the crop run.
    pub subject_score: f32,
    pub mask_area: u32,
    /// Time of the model work of this request (model loads, the image encoding, and the model
    /// runs); 0 when all results came from the image entry.
    pub model_ms: u64,
}

/// A model of the set: empty until the first request that needs it (issue #1647).
type ModelSlot<T> = Mutex<Option<Box<T>>>;

/// The checked model directory, the backend of its device, and the models that requests have
/// loaded so far.
struct LoadedModelSet {
    set: ModelSet,
    directory: PathBuf,
    device: String,
    backend: Box<dyn SegmentationBackend>,
    /// The loaded models in load order.
    models: Mutex<Vec<ModelResidency>>,
    thresholds: HeadThresholds,
    encoder: ModelSlot<dyn SegmentationEncoder>,
    decoder: ModelSlot<dyn SegmentationDecoder>,
    head: ModelSlot<dyn SegmentationHead>,
    subject: ModelSlot<dyn SubjectModel>,
    sky_head: ModelSlot<dyn SkyHeadModel>,
    portrait: ModelSlot<dyn PortraitModel>,
}

impl LoadedModelSet {
    /// Runs @p run on the model of @p slot. The first call loads the model with @p load; the
    /// mutex of the slot stays locked during the load and the run, so one call per model runs at
    /// a time and two requests load a model once. A failed load keeps the slot empty, so the next
    /// request loads again, and returns `ModelNotReady` with the backend error.
    fn with_model<T: ?Sized, R>(
        &self,
        slot: &ModelSlot<T>,
        role: SegmentationModelRole,
        load: impl FnOnce(&dyn SegmentationBackend, &Path) -> anyhow::Result<Box<T>>,
        run: impl FnOnce(&mut T) -> Result<R, SegmentationError>,
    ) -> Result<R, SegmentationError> {
        let mut model = slot.lock().map_err(|_| poisoned(role.as_str()))?;
        if model.is_none() {
            let started = Instant::now();
            let loaded = load(self.backend.as_ref(), &self.directory)
                .map_err(|err| SegmentationError::ModelNotReady(format!("{err:#}")))?;
            let residency = ModelResidency {
                role,
                device: self.backend.device_label(role),
                load_ms: elapsed_ms(started),
            };
            info!(
                "loaded segmentation {} on {} in {} ms",
                role.as_str(),
                residency.device,
                residency.load_ms
            );
            self.models
                .lock()
                .map_err(|_| poisoned("model list"))?
                .push(residency);
            *model = Some(loaded);
        }
        match model.as_mut() {
            Some(model) => run(model.as_mut()),
            None => unreachable!("the model is loaded above"),
        }
    }
}

/// See the module documentation.
pub struct SegmentationEngine {
    factory: Arc<dyn SegmentationBackendFactory>,
    models: RwLock<Option<LoadedModelSet>>,
    sessions: Mutex<HashMap<String, Arc<ImageEntry>>>,
    cache: Mutex<ImageEmbeddingCache<Arc<ImageEntry>>>,
}

fn poisoned(what: &str) -> SegmentationError {
    SegmentationError::Inference(format!("segmentation {what} lock poisoned"))
}

fn not_loaded() -> SegmentationError {
    SegmentationError::ModelNotReady("segmentation models are not loaded".to_string())
}

fn inference(err: anyhow::Error) -> SegmentationError {
    SegmentationError::Inference(format!("{err:#}"))
}

fn elapsed_ms(started: Instant) -> u64 {
    started.elapsed().as_millis() as u64
}

/// The value of @p slot, computed by @p compute when the slot is empty. The slot mutex stays
/// locked during the computation, so a second request on the same image waits for the first
/// result. A failure stores nothing. The flag is true when this call computed the value.
fn result_of<T>(
    slot: &ResultSlot<T>,
    compute: impl FnOnce() -> Result<T, SegmentationError>,
) -> Result<(Arc<T>, bool), SegmentationError> {
    let mut stored = slot.lock().map_err(|_| poisoned("image entry"))?;
    if let Some(value) = stored.as_ref() {
        return Ok((value.clone(), false));
    }
    let value = Arc::new(compute()?);
    *stored = Some(value.clone());
    Ok((value, true))
}

/// Reads `model_set.json` of the model directory and checks that this sidecar supports its
/// version (AI Models plan, AM5). A missing or invalid file, or a version outside
/// [`MODEL_SET_MINIMUM_VERSION`, `MODEL_SET_MAXIMUM_VERSION`], is not ready; a directory that a
/// developer filled without the file is not accepted.
fn check_model_set(directory: &Path) -> Result<ModelSet, SegmentationError> {
    let path = directory.join(MODEL_SET_FILE);
    let text = std::fs::read_to_string(&path).map_err(|err| {
        SegmentationError::ModelNotReady(format!(
            "the AI Mask model set file {} cannot be read: {err}",
            path.display()
        ))
    })?;
    let set = model_set_from_json(&text).map_err(|err| {
        SegmentationError::ModelNotReady(format!(
            "the AI Mask model set file {} is not valid: {err:#}",
            path.display()
        ))
    })?;
    let version = set.version;
    if !(MODEL_SET_MINIMUM_VERSION..=MODEL_SET_MAXIMUM_VERSION).contains(&version) {
        return Err(SegmentationError::ModelNotReady(format!(
            "AI Mask model set version {version} in {} is not supported: this sidecar runs \
             versions {MODEL_SET_MINIMUM_VERSION} to {MODEL_SET_MAXIMUM_VERSION}",
            path.display()
        )));
    }
    Ok(set)
}

/// Reads the head thresholds of the model directory (SM3.C plan, decision C6).
fn read_head_thresholds(directory: &Path) -> Result<HeadThresholds, SegmentationError> {
    let path = directory.join(HEAD_THRESHOLDS_FILE);
    let text = std::fs::read_to_string(&path).map_err(|err| {
        SegmentationError::ModelNotReady(format!(
            "segmentation head thresholds {} cannot be read: {err}",
            path.display()
        ))
    })?;
    task_masks::head_thresholds_from_json(&text)
        .map_err(|err| SegmentationError::ModelNotReady(format!("{}: {err:#}", path.display())))
}

fn alpha_mask(alpha: &SubjectAlpha, values: Vec<f32>, mask_box: MaskBox) -> TaskMask {
    TaskMask {
        width: alpha.width as u32,
        height: alpha.height as u32,
        values: TaskMaskValues::Alpha { values, mask_box },
    }
}

/// The People list of @p head (SM3.D plan, section 2.3, steps 1 and 2): the SM3.C presence and
/// list rules, and the crop of each listed person from the session image @p rgb8 of @p width x
/// @p height (decisions E3 and E4). Presence below the threshold or no box: no crops and the "not
/// found" message.
fn people_list_of(
    thresholds: &HeadThresholds,
    head: &HeadOutput,
    rgb8: &[u8],
    width: usize,
    height: usize,
) -> anyhow::Result<PeopleList> {
    let presence = task_masks::person_presence(head);
    let threshold = thresholds.person_presence;
    let mut people = PeopleList {
        presence,
        presence_threshold: threshold,
        persons: Vec::new(),
        message: String::new(),
    };
    if presence < threshold {
        people.message =
            format!("No people found: person presence {presence:.3} is below {threshold:.3}.");
        return Ok(people);
    }
    let boxes = task_masks::decode_people(head);
    let listed = task_masks::people_list(&boxes, thresholds.people_list, true);
    if listed.is_empty() {
        people.message =
            format!("No people found: presence {presence:.3}, but the head found no person box.");
        return Ok(people);
    }
    for person in listed {
        let rect = task_masks::person_crop_rect(&person, width, height);
        let image = task_masks::person_crop_image(rgb8, width, height, rect)?;
        people.persons.push(PersonCrop {
            person,
            rect,
            image,
        });
    }
    Ok(people)
}

/// The normalized rectangle of the crop of @p crop on an image of @p width x @p height (SM3.D
/// decision E10).
fn crop_mask_box(crop: &PersonCrop, width: usize, height: usize) -> MaskBox {
    let (width, height) = (width as f32, height as f32);
    MaskBox {
        x0: crop.rect.x0 as f32 / width,
        y0: crop.rect.y0 as f32 / height,
        x1: crop.rect.x1 as f32 / width,
        y1: crop.rect.y1 as f32 / height,
    }
}

/// The People list entries of @p people. With @p subject, the Subject alpha of the image, each
/// entry has its `subject_fraction` and `in_subject` (SM3.D decision E8); without it, 0 and false.
fn person_list_entries(
    people: &PeopleList,
    subject: Option<&SubjectAlpha>,
) -> Vec<PersonListEntry> {
    people
        .persons
        .iter()
        .map(|crop| {
            let prompt_box = crop.person.prompt_box();
            let subject_fraction = subject.map_or(0.0, |alpha| {
                task_masks::subject_fraction(alpha, &crop.person)
            });
            PersonListEntry {
                x0: prompt_box.x0,
                y0: prompt_box.y0,
                x1: prompt_box.x1,
                y1: prompt_box.y1,
                score: crop.person.score,
                subject_fraction,
                in_subject: subject.is_some()
                    && subject_fraction >= task_masks::PERSON_IN_SUBJECT_FRACTION,
            }
        })
        .collect()
}

/// Checks the task and the person index of @p request (SM3.D decision E11) before any model work.
fn validate_task_request(request: &TaskRequest) -> Result<(), SegmentationError> {
    match (request.task, request.person_index) {
        (SegmentationTask::Person, None) => Err(SegmentationError::InvalidInput(
            "the Person task needs a person index".to_string(),
        )),
        (SegmentationTask::Person, Some(_)) | (_, None) => Ok(()),
        (task, Some(_)) => Err(SegmentationError::InvalidInput(format!(
            "a person index is only valid for the Person task, not for {task:?}"
        ))),
    }
}

/// Checks the image and the key of @p request before any model work.
fn validate_start_request(request: &StartSessionRequest<'_>) -> Result<(), SegmentationError> {
    if request.image_key.len() > MAX_IMAGE_KEY_BYTES {
        return Err(SegmentationError::InvalidInput(format!(
            "segmentation image key has {} bytes, more than {MAX_IMAGE_KEY_BYTES}",
            request.image_key.len()
        )));
    }
    let Some(image) = request.image else {
        if request.image_key.is_empty() {
            return Err(SegmentationError::InvalidInput(
                "a segmentation start request needs pixels or an image key".to_string(),
            ));
        }
        return Ok(());
    };
    let (width, height) = (image.width, image.height);
    if width == 0 || height == 0 || width.max(height) > MAX_IMAGE_EDGE {
        return Err(SegmentationError::InvalidInput(format!(
            "segmentation image {width}x{height} must have a long edge of 1 to {MAX_IMAGE_EDGE} px"
        )));
    }
    let expected = width as usize * height as usize * 3;
    if image.rgb8.len() != expected {
        return Err(SegmentationError::InvalidInput(format!(
            "segmentation image {width}x{height} needs {expected} RGB8 bytes, got {}",
            image.rgb8.len()
        )));
    }
    Ok(())
}

impl SegmentationEngine {
    /// An engine without loaded models. @p factory makes the platform backend of each load.
    pub fn new(factory: Arc<dyn SegmentationBackendFactory>) -> Self {
        Self {
            factory,
            models: RwLock::new(None),
            sessions: Mutex::new(HashMap::new()),
            cache: Mutex::new(ImageEmbeddingCache::new(IMAGE_EMBEDDING_CACHE_CAPACITY)),
        }
    }

    /// Ends all sessions and clears the image embedding cache. The caller holds the write lock of
    /// the model set.
    fn clear_embeddings(&self) -> Result<(), SegmentationError> {
        self.sessions
            .lock()
            .map_err(|_| poisoned("session"))?
            .clear();
        self.cache.lock().map_err(|_| poisoned("cache"))?.clear();
        Ok(())
    }

    /// Checks the model set in @p directory for @p device and makes it the loaded set (SM3.C plan,
    /// decision C6; SM3.E plan; issue #1647). The directory must hold a `model_set.json` of a
    /// supported version (AI Models plan, AM5), the head thresholds, and the files of the
    /// encoder, the decoder, the people and sky head, S3OD, and the sky head. The portrait file
    /// is checked at first use, so missing portrait data affects only those tasks. No model loads here:
    /// each model loads at the first request that needs it.
    ///
    /// The same directory and device again keep the loaded models, the sessions, and the cache.
    /// Another directory or device ends all sessions, clears the cache, and unloads the old models
    /// before it checks. A failed check leaves no model set and returns the error.
    /// Returns the identity of the checked set for the response header.
    pub fn load(&self, directory: &Path, device: &str) -> Result<&'static str, SegmentationError> {
        if directory.as_os_str().is_empty() || !directory.is_absolute() {
            return Err(SegmentationError::InvalidInput(format!(
                "segmentation model directory {:?} is not an absolute path",
                directory
            )));
        }
        let backend = self
            .factory
            .create(device)
            .map_err(|err| SegmentationError::InvalidInput(err.to_string()))?;
        let device_label = backend.device_label(SegmentationModelRole::Encoder);
        let mut models = self.models.write().map_err(|_| poisoned("model set"))?;
        if let Some(loaded) = models.as_ref()
            && loaded.directory == directory
            && loaded.device == device_label
            && loaded.backend.backend_name() == backend.backend_name()
        {
            return Ok(loaded.set.id());
        }
        self.clear_embeddings()?;
        if models.take().is_some() {
            info!("unloaded segmentation models");
        }

        let set = check_model_set(directory)?;
        let id = set.id();
        let thresholds = read_head_thresholds(directory)?;
        for role in SegmentationModelRole::V1_ROLES {
            backend
                .check_model_file(directory, role)
                .map_err(|err| SegmentationError::ModelNotReady(format!("{err:#}")))?;
        }
        info!(
            "checked the segmentation model set {} for {device_label}; each model loads at its first use",
            directory.display()
        );
        *models = Some(LoadedModelSet {
            set,
            directory: directory.to_path_buf(),
            device: device_label,
            backend,
            models: Mutex::new(Vec::new()),
            thresholds,
            encoder: Mutex::new(None),
            decoder: Mutex::new(None),
            head: Mutex::new(None),
            subject: Mutex::new(None),
            sky_head: Mutex::new(None),
            portrait: Mutex::new(None),
        });
        Ok(id)
    }

    /// Ends all sessions, clears the cache, and unloads the models. Waits for running model
    /// loads and calls. Idempotent.
    pub fn unload(&self) -> Result<(), SegmentationError> {
        let mut models = self.models.write().map_err(|_| poisoned("model set"))?;
        self.clear_embeddings()?;
        if models.take().is_some() {
            info!("unloaded segmentation models");
        }
        Ok(())
    }

    /// The load state. `models` lists the models that requests have loaded, in load order.
    pub fn status(&self) -> Result<SegmentationStatus, SegmentationError> {
        let models = self.models.read().map_err(|_| poisoned("model set"))?;
        let session_count = self.sessions.lock().map_err(|_| poisoned("session"))?.len();
        let cached_image_count = self.cache.lock().map_err(|_| poisoned("cache"))?.len();
        Ok(match models.as_ref() {
            Some(loaded) => SegmentationStatus {
                loaded: true,
                model_set_id: loaded.set.id(),
                model_directory: loaded.directory.display().to_string(),
                device: loaded.device.clone(),
                backend: loaded.backend.backend_name().to_string(),
                models: loaded
                    .models
                    .lock()
                    .map_err(|_| poisoned("model list"))?
                    .clone(),
                session_count,
                cached_image_count,
            },
            None => SegmentationStatus {
                loaded: false,
                model_set_id: MODEL_SET_ID,
                model_directory: String::new(),
                device: String::new(),
                backend: String::new(),
                models: Vec::new(),
                session_count,
                cached_image_count,
            },
        })
    }

    fn check_session_capacity(&self) -> Result<(), SegmentationError> {
        let count = self.sessions.lock().map_err(|_| poisoned("session"))?.len();
        if count >= MAX_SESSIONS {
            return Err(SegmentationError::InvalidInput(format!(
                "{count} segmentation sessions are open; end a session before starting another (limit {MAX_SESSIONS})"
            )));
        }
        Ok(())
    }

    fn insert_session(&self, entry: Arc<ImageEntry>) -> Result<String, SegmentationError> {
        let session_id = uuid::Uuid::new_v4().to_string();
        self.sessions
            .lock()
            .map_err(|_| poisoned("session"))?
            .insert(session_id.clone(), entry);
        Ok(session_id)
    }

    fn session_entry(&self, session_id: &str) -> Result<Arc<ImageEntry>, SegmentationError> {
        self.sessions
            .lock()
            .map_err(|_| poisoned("session"))?
            .get(session_id)
            .cloned()
            .ok_or_else(|| {
                SegmentationError::SessionNotFound(format!(
                    "segmentation session {session_id:?} does not exist"
                ))
            })
    }

    /// Starts a session (SM3.B plan section 2.1; issue #1647).
    ///
    /// A cached image key starts the session with the cached image entry and its results.
    /// Otherwise the start keeps a copy of the pixels in a new image entry and runs no model: the
    /// encoder, the people and sky head, and S3OD run at the first request that needs them. A
    /// non-empty key stores the new image entry in the cache. A request without pixels and with
    /// an unknown key fails with `ImageNotCached`. No session and no cache entry is kept after a
    /// failure.
    pub fn start_session(
        &self,
        request: StartSessionRequest<'_>,
    ) -> Result<StartedSession, SegmentationError> {
        validate_start_request(&request)?;
        let models = self.models.read().map_err(|_| poisoned("model set"))?;
        let model_set_id = models.as_ref().ok_or_else(not_loaded)?.set.id();
        self.check_session_capacity()?;

        let key = request.image_key;
        if !key.is_empty() {
            let cached = self.cache.lock().map_err(|_| poisoned("cache"))?.get(key);
            if let Some(entry) = cached {
                let (image_width, image_height) = (entry.width as u32, entry.height as u32);
                let session_id = self.insert_session(entry)?;
                info!("started segmentation session {session_id} from the cached image {key:?}");
                return Ok(StartedSession {
                    model_set_id,
                    session_id,
                    start_ms: 0,
                    from_cache: true,
                    image_width,
                    image_height,
                });
            }
        }
        let Some(image) = request.image else {
            return Err(SegmentationError::ImageNotCached(format!(
                "the segmentation image {key:?} is not cached; send its pixels"
            )));
        };

        let started = Instant::now();
        let (width, height) = (image.width, image.height);
        let entry = Arc::new(ImageEntry::new(
            width as usize,
            height as usize,
            image.rgb8.to_vec(),
        ));
        let start_ms = elapsed_ms(started);

        self.check_session_capacity()?;
        if !key.is_empty() {
            self.cache
                .lock()
                .map_err(|_| poisoned("cache"))?
                .insert(key.to_string(), entry.clone());
        }
        let session_id = self.insert_session(entry)?;
        info!("started segmentation session {session_id} ({width}x{height}) in {start_ms} ms");
        Ok(StartedSession {
            model_set_id,
            session_id,
            start_ms,
            from_cache: false,
            image_width: width,
            image_height: height,
        })
    }

    /// The encoder input and the image embedding of @p entry, computed once (SM3.B). The flag is
    /// true when this call ran the encoder.
    fn encoded_image(
        loaded: &LoadedModelSet,
        entry: &ImageEntry,
    ) -> Result<(Arc<EncodedImage>, bool), SegmentationError> {
        result_of(&entry.encoded, || {
            let started = Instant::now();
            let encoder_input = sam2::preprocess_image(&entry.rgb8, entry.width, entry.height)
                .map_err(inference)?;
            let prepare_ms = elapsed_ms(started);
            let features = loaded.with_model(
                &loaded.encoder,
                SegmentationModelRole::Encoder,
                |backend, directory| backend.load_encoder(directory),
                |encoder| {
                    let started = Instant::now();
                    let features = encoder.encode(&encoder_input).map_err(inference)?;
                    info!(
                        "encoded the segmentation image ({}x{}) in {} ms (input {prepare_ms} ms)",
                        entry.width,
                        entry.height,
                        elapsed_ms(started)
                    );
                    Ok(features)
                },
            )?;
            Ok(EncodedImage {
                encoder_input,
                features,
            })
        })
    }

    /// The People list of @p entry and its person crops, computed once (SM3.D plan, section 2.3,
    /// steps 1 and 2). The flag is true when this call ran the head.
    fn people_of(
        loaded: &LoadedModelSet,
        entry: &ImageEntry,
    ) -> Result<(Arc<PeopleResult>, bool), SegmentationError> {
        result_of(&entry.people, || {
            let (encoded, _) = Self::encoded_image(loaded, entry)?;
            let head = loaded.with_model(
                &loaded.head,
                SegmentationModelRole::Head,
                |backend, directory| backend.load_head(directory),
                |head| head.run(&encoded.features).map_err(inference),
            )?;
            let started = Instant::now();
            let list = people_list_of(
                &loaded.thresholds,
                &head,
                &entry.rgb8,
                entry.width,
                entry.height,
            )
            .map_err(inference)?;
            info!(
                "made the People list ({} people) in {} ms",
                list.persons.len(),
                elapsed_ms(started)
            );
            Ok(PeopleResult::new(list))
        })
    }

    /// Runs the decoder once with @p prompt on the embedding of @p session_id and selects the
    /// masks (section 2.4 of the SM3.A plan). The first request of an image runs the encoder.
    pub fn decode(
        &self,
        session_id: &str,
        prompt: SegmentationPrompt,
    ) -> Result<DecodeResult, SegmentationError> {
        sam2::validate_prompt(&prompt).map_err(SegmentationError::InvalidInput)?;
        let models = self.models.read().map_err(|_| poisoned("model set"))?;
        let loaded = models.as_ref().ok_or_else(not_loaded)?;
        let entry = self.session_entry(session_id)?;

        let started = Instant::now();
        let (encoded, _) = Self::encoded_image(loaded, &entry)?;
        let masks = Self::decode_features(loaded, &encoded.features, prompt)?;
        Ok(DecodeResult {
            model_set_id: loaded.set.id(),
            masks,
            decoder_ms: elapsed_ms(started),
        })
    }

    /// Runs the decoder once with the valid @p prompt on @p features and selects the masks.
    fn decode_features(
        loaded: &LoadedModelSet,
        features: &Arc<dyn ImageFeatures>,
        prompt: SegmentationPrompt,
    ) -> Result<DecodedMasks, SegmentationError> {
        let is_click = prompt.is_click();
        let (coords, labels) = sam2::model_prompt(&prompt);
        let point_count = labels.len();
        let has_mask_input = !prompt.mask_input.is_empty();
        let tensor =
            |shape: Vec<usize>, data: Vec<f32>| TensorF32::new(shape, data).map_err(inference);
        let decoder_prompt = DecoderPrompt {
            point_coords: tensor(vec![1, point_count, 2], coords)?,
            point_labels: tensor(vec![1, point_count], labels)?,
            mask_input: if has_mask_input {
                tensor(MASK_INPUT_SHAPE.to_vec(), prompt.mask_input)?
            } else {
                TensorF32::zeros(MASK_INPUT_SHAPE.to_vec())
            },
            has_mask_input: tensor(vec![1], vec![if has_mask_input { 1.0 } else { 0.0 }])?,
        };
        let output = loaded.with_model(
            &loaded.decoder,
            SegmentationModelRole::Decoder,
            |backend, directory| backend.load_decoder(directory),
            |decoder| decoder.decode(features, &decoder_prompt).map_err(inference),
        )?;
        sam2::select_masks(&output.mask_logits, &output.iou_scores, is_click).map_err(inference)
    }

    /// Runs the task mask @p request on the image of @p session_id (SM3.C plan, section 2; SM3.D
    /// plan, sections 2.1 to 2.4).
    ///
    /// Each result is computed once per image entry with the models that it needs (issue #1647):
    /// Subject and Background run S3OD on the pixels; Sky runs the encoder and the sky head;
    /// People runs the encoder, the people and sky head, and S3OD; Person runs S3OD on a person
    /// crop. Portrait tasks share the six probabilities of each pixel. Later requests read
    /// the results from the entry. A task that finds nothing is a
    /// successful result without a mask. An invalid task, person index, or session fails before
    /// any model work.
    pub fn run_task(
        &self,
        session_id: &str,
        request: TaskRequest,
    ) -> Result<TaskResult, SegmentationError> {
        validate_task_request(&request)?;
        let models = self.models.read().map_err(|_| poisoned("model set"))?;
        let loaded = models.as_ref().ok_or_else(not_loaded)?;
        let entry = self.session_entry(session_id)?;
        let started = Instant::now();
        let (mut result, computed) = match (request.task, request.person_index) {
            (SegmentationTask::Portrait(task), _) => Self::portrait_task(loaded, &entry, task)?,
            (SegmentationTask::Sky, _) => Self::sky_task(loaded, &entry)?,
            (SegmentationTask::People, _) => Self::people_task(loaded, &entry)?,
            (SegmentationTask::Person, Some(index)) => Self::person_task(loaded, &entry, index)?,
            (SegmentationTask::Person, None) => unreachable!("validate_task_request"),
            (SegmentationTask::Subject | SegmentationTask::Background, _) => {
                Self::subject_task(loaded, &entry, request.task)?
            }
        };
        result.model_set_id = loaded.set.id();
        if computed {
            result.model_ms = elapsed_ms(started);
            info!(
                "ran segmentation task {:?} in {} ms",
                request.task, result.model_ms
            );
        }
        Ok(result)
    }

    /// Only a complete, validated probability grid enters the image slot. An unavailable
    /// portrait role does not prevent use of the original tasks.
    fn portrait_task(
        loaded: &LoadedModelSet,
        entry: &ImageEntry,
        task: PortraitTask,
    ) -> Result<(TaskResult, bool), SegmentationError> {
        if !loaded.set.has_portrait {
            return Err(SegmentationError::ModelNotReady(format!(
                "{} lacks selfie_multiclass, required from AI Mask v2",
                loaded.set.id()
            )));
        }
        let (probabilities, computed) = result_of(&entry.portrait, || {
            let pixels = portrait::pixel_values(&entry.rgb8, entry.width, entry.height)
                .map_err(inference)?;
            let logits = loaded.with_model(
                &loaded.portrait,
                SegmentationModelRole::SelfieMulticlass,
                |backend, directory| backend.load_portrait(directory),
                |model| model.run(&pixels).map_err(inference),
            )?;
            PortraitProbabilities::from_logits(logits).map_err(inference)
        })?;
        let values = probabilities.alpha(task);
        let mut result = TaskResult {
            mask_area: task_masks::alpha_area(&values),
            presence: values.iter().copied().fold(0.0, f32::max),
            presence_threshold: task_masks::ALPHA_INSIDE,
            ..Default::default()
        };
        if result.mask_area == 0 {
            result.message = format!("No {task:?} alpha reaches {}.", result.presence_threshold);
        } else {
            result.mask = Some(TaskMask {
                width: PORTRAIT_SIZE as u32,
                height: PORTRAIT_SIZE as u32,
                values: TaskMaskValues::Alpha {
                    values,
                    mask_box: MaskBox::FULL_IMAGE,
                },
            });
        }
        Ok((result, computed))
    }

    fn sky_task(
        loaded: &LoadedModelSet,
        entry: &ImageEntry,
    ) -> Result<(TaskResult, bool), SegmentationError> {
        let (sky, computed) = result_of(&entry.sky, || Self::compute_sky_alpha(loaded, entry))?;
        let mut result = TaskResult {
            presence: sky.presence,
            presence_threshold: sky.presence_threshold,
            message: sky.message.clone(),
            ..Default::default()
        };
        if let Some(values) = &sky.alpha {
            result.mask_area = task_masks::alpha_area(values);
            result.mask = Some(TaskMask {
                width: SKY_ALPHA_SIZE as u32,
                height: SKY_ALPHA_SIZE as u32,
                values: TaskMaskValues::Alpha {
                    values: values.clone(),
                    mask_box: MaskBox::FULL_IMAGE,
                },
            });
        }
        Ok((result, computed))
    }

    /// Sky rule of the SM3.E plan: one sky head run on the encoder outputs and the encoder input
    /// of the image; found when the sky share of the alpha is at least
    /// `task_masks::SKY_FOUND_SHARE`.
    fn compute_sky_alpha(
        loaded: &LoadedModelSet,
        entry: &ImageEntry,
    ) -> Result<SkyResult, SegmentationError> {
        let (encoded, _) = Self::encoded_image(loaded, entry)?;
        let alpha = loaded
            .with_model(
                &loaded.sky_head,
                SegmentationModelRole::SkyHead,
                |backend, directory| backend.load_sky_head(directory),
                |sky_head| {
                    let started = Instant::now();
                    let alpha = sky_head
                        .run(&encoded.features, &encoded.encoder_input)
                        .map_err(inference)?;
                    info!("ran the sky head in {} ms", elapsed_ms(started));
                    Ok(alpha)
                },
            )?
            .into_data();
        let share = task_masks::sky_share(&alpha);
        let threshold = task_masks::SKY_FOUND_SHARE;
        let mut sky = SkyResult {
            presence: share,
            presence_threshold: threshold,
            alpha: None,
            message: String::new(),
        };
        if share < threshold {
            sky.message = format!(
                "No sky found: the sky alpha reaches {} on {:.3} % of the image, less than {:.3} %.",
                task_masks::ALPHA_INSIDE,
                share * 100.0,
                threshold * 100.0
            );
            return Ok(sky);
        }
        sky.alpha = Some(alpha);
        Ok(sky)
    }

    /// One S3OD run on @p input with the resident model (SM3.D decision D22), and the selected
    /// alpha without the padding. Used for the photo and for each person crop.
    fn subject_alpha_of(
        loaded: &LoadedModelSet,
        input: &SubjectInputImage,
    ) -> Result<SubjectAlpha, SegmentationError> {
        let started = Instant::now();
        let pixel_values = task_masks::subject_pixel_values(input).map_err(inference)?;
        let prepare_ms = elapsed_ms(started);
        let (output, run_ms) = loaded.with_model(
            &loaded.subject,
            SegmentationModelRole::Subject,
            |backend, directory| backend.load_subject_model(directory),
            |subject| {
                let started = Instant::now();
                let output = subject.run(&pixel_values).map_err(inference)?;
                Ok((output, elapsed_ms(started)))
            },
        )?;
        let started = Instant::now();
        let alpha = task_masks::select_subject_alpha(&output, input).map_err(inference)?;
        // A model run far above the measured 200 ms on DirectML shows that the GPU memory of the
        // sidecar does not fit next to the other processes (issue #530).
        info!(
            "ran S3OD in {} ms (model run {run_ms} ms)",
            prepare_ms + run_ms + elapsed_ms(started)
        );
        Ok(alpha)
    }

    /// The Subject alpha of @p entry, computed once from the pixels (SM3.C plan, section 2.5 and
    /// decision C8). The flag is true when this call ran S3OD.
    fn photo_subject_alpha(
        loaded: &LoadedModelSet,
        entry: &ImageEntry,
    ) -> Result<(Arc<SubjectAlpha>, bool), SegmentationError> {
        result_of(&entry.subject, || {
            let input = task_masks::subject_input_image(&entry.rgb8, entry.width, entry.height)
                .map_err(inference)?;
            Self::subject_alpha_of(loaded, &input)
        })
    }

    /// People rule of the SM3.D plan, section 2.3, step 3: not found without people, with no S3OD
    /// run (E6); else the Subject alpha, found also when no value reaches 0.5 (E7), and the People
    /// list with `subject_fraction` and `in_subject` (E8). No decoder run.
    fn people_task(
        loaded: &LoadedModelSet,
        entry: &ImageEntry,
    ) -> Result<(TaskResult, bool), SegmentationError> {
        let (people, listed) = Self::people_of(loaded, entry)?;
        let people = &people.list;
        let mut result = TaskResult {
            presence: people.presence,
            presence_threshold: people.presence_threshold,
            message: people.message.clone(),
            ..Default::default()
        };
        if people.persons.is_empty() {
            return Ok((result, listed));
        }
        let (alpha, computed) = Self::photo_subject_alpha(loaded, entry)?;
        result.people = person_list_entries(people, Some(&alpha));
        result.subject_score = alpha.score;
        result.mask_area = task_masks::alpha_area(&alpha.values);
        result.mask = Some(alpha_mask(
            &alpha,
            alpha.values.clone(),
            MaskBox::FULL_IMAGE,
        ));
        Ok((result, listed || computed))
    }

    /// Person rule of the SM3.D plan, section 2.4: the S3OD alpha of the stored crop of person
    /// @p index, computed once (E2, E4); not found when no value reaches 0.5 (E9). The People list
    /// carries the fractions of the stored Subject alpha, when the image has one.
    fn person_task(
        loaded: &LoadedModelSet,
        entry: &ImageEntry,
        index: u32,
    ) -> Result<(TaskResult, bool), SegmentationError> {
        let (people_result, listed) = Self::people_of(loaded, entry)?;
        let people = &people_result.list;
        let (Some(crop), Some(slot)) = (
            people.persons.get(index as usize),
            people_result.person_alphas.get(index as usize),
        ) else {
            return Err(SegmentationError::InvalidInput(format!(
                "person index {index} is outside the People list of {} people",
                people.persons.len()
            )));
        };
        let (alpha, computed) = result_of(slot, || {
            let input = task_masks::subject_input_image(
                &crop.image.rgb8,
                crop.image.width,
                crop.image.height,
            )
            .map_err(inference)?;
            Self::subject_alpha_of(loaded, &input)
        })?;
        let computed = listed || computed;
        let subject = entry
            .subject
            .lock()
            .map_err(|_| poisoned("image entry"))?
            .clone();
        let mut result = TaskResult {
            presence: people.presence,
            presence_threshold: people.presence_threshold,
            people: person_list_entries(people, subject.as_deref()),
            subject_score: alpha.score,
            ..Default::default()
        };
        let area = task_masks::alpha_area(&alpha.values);
        if area == 0 {
            result.message = format!(
                "No person found in the crop of person {index}: no alpha value reaches {} (S3OD score {:.3}).",
                task_masks::ALPHA_INSIDE,
                alpha.score
            );
            return Ok((result, computed));
        }
        result.mask_area = area;
        result.mask = Some(alpha_mask(
            &alpha,
            alpha.values.clone(),
            crop_mask_box(crop, entry.width, entry.height),
        ));
        Ok((result, computed))
    }

    /// Subject and Background rules of the SM3.C plan, section 2.5 and decisions C1 and C9.
    fn subject_task(
        loaded: &LoadedModelSet,
        entry: &ImageEntry,
        task: SegmentationTask,
    ) -> Result<(TaskResult, bool), SegmentationError> {
        let (alpha, computed) = Self::photo_subject_alpha(loaded, entry)?;
        let mut result = TaskResult {
            subject_score: alpha.score,
            ..Default::default()
        };
        if task_masks::alpha_area(&alpha.values) == 0 {
            result.message = format!(
                "No subject found: no Subject alpha value reaches {} (S3OD score {:.3}).",
                task_masks::ALPHA_INSIDE,
                alpha.score
            );
            return Ok((result, computed));
        }
        let values: Vec<f32> = match task {
            SegmentationTask::Background => alpha.values.iter().map(|value| 1.0 - value).collect(),
            _ => alpha.values.clone(),
        };
        let area = task_masks::alpha_area(&values);
        if area == 0 {
            result.message = format!(
                "No background found: the subject covers the whole image (S3OD score {:.3}).",
                alpha.score
            );
            return Ok((result, computed));
        }
        result.mask_area = area;
        result.mask = Some(alpha_mask(&alpha, values, MaskBox::FULL_IMAGE));
        Ok((result, computed))
    }

    /// Ends @p session_id. Returns false when the session does not exist. The cache entry of the
    /// session image stays.
    pub fn end_session(&self, session_id: &str) -> Result<bool, SegmentationError> {
        Ok(self
            .sessions
            .lock()
            .map_err(|_| poisoned("session"))?
            .remove(session_id)
            .is_some())
    }
}

#[cfg(test)]
mod tests {
    mod portrait;
    use std::sync::atomic::Ordering;

    use super::super::model_set::{
        CENTER_LOGITS_SHAPE, CENTER_OFFSET_SHAPE, HEAD_GRID, LOG_SIZE_SHAPE, LOGIT_SIZE,
        PRESENCE_LOGITS_SHAPE, SKY_LOGITS_SHAPE,
    };
    use super::super::sam2::{PointLabel, PromptBox, PromptPoint};
    use super::super::task_masks::PixelRect;
    use super::super::test_support::{
        FAKE_HEAD_THRESHOLDS, FAKE_TOKEN_AREAS, FakeCalls, FakeFactory, empty_head_output,
        model_directory, model_set_json,
    };
    use super::*;

    fn engine_with(factory: FakeFactory) -> (SegmentationEngine, Arc<FakeCalls>) {
        let calls = factory.calls.clone();
        (SegmentationEngine::new(Arc::new(factory)), calls)
    }

    fn loaded_engine() -> (SegmentationEngine, Arc<FakeCalls>) {
        let (engine, calls) = engine_with(FakeFactory::new());
        engine.load(&model_directory("a"), "fake").expect("load");
        (engine, calls)
    }

    fn gray_image(width: u32, height: u32) -> Vec<u8> {
        vec![100u8; width as usize * height as usize * 3]
    }

    fn start_keyed(
        engine: &SegmentationEngine,
        image_key: &str,
    ) -> Result<StartedSession, SegmentationError> {
        let pixels = gray_image(64, 48);
        engine.start_session(StartSessionRequest {
            image: Some(RgbImageView {
                width: 64,
                height: 48,
                rgb8: &pixels,
            }),
            image_key,
        })
    }

    fn start(engine: &SegmentationEngine) -> Result<StartedSession, SegmentationError> {
        start_keyed(engine, "")
    }

    fn start_key_only(
        engine: &SegmentationEngine,
        image_key: &str,
    ) -> Result<StartedSession, SegmentationError> {
        engine.start_session(StartSessionRequest {
            image: None,
            image_key,
        })
    }

    fn click(x: f32, y: f32) -> SegmentationPrompt {
        SegmentationPrompt {
            points: vec![PromptPoint {
                x,
                y,
                label: PointLabel::Add,
            }],
            ..Default::default()
        }
    }

    #[test]
    fn start_session_before_load_reports_model_not_ready() {
        let (engine, calls) = engine_with(FakeFactory::new());
        assert!(matches!(
            start(&engine),
            Err(SegmentationError::ModelNotReady(_))
        ));
        assert_eq!(engine.status().expect("status").session_count, 0);
        assert_eq!(calls.encoder_runs.load(Ordering::SeqCst), 0);
    }

    fn resident_roles(engine: &SegmentationEngine) -> Vec<SegmentationModelRole> {
        engine
            .status()
            .expect("status")
            .models
            .iter()
            .map(|model| model.role)
            .collect()
    }

    #[test]
    fn model_load_failure_fails_the_request_and_the_next_request_loads_again() {
        let mut factory = FakeFactory::new();
        factory.failing_role = Some(SegmentationModelRole::Decoder);
        let (engine, calls) = engine_with(factory);
        calls.load_failures.store(1, Ordering::SeqCst);
        engine
            .load(&model_directory("a"), "fake")
            .expect("the check loads no model");
        let session = start_keyed(&engine, "photo-a").expect("start");
        let err = engine
            .decode(&session.session_id, click(0.5, 0.5))
            .expect_err("decoder load fails");
        assert!(
            matches!(&err, SegmentationError::ModelNotReady(message) if message.contains("fake decoder file is damaged")),
            "{err}"
        );
        // The encoder loaded and ran; the decoder is not resident, and the session stays.
        assert_eq!(
            resident_roles(&engine),
            vec![SegmentationModelRole::Encoder]
        );
        let status = engine.status().expect("status");
        assert!(status.loaded);
        assert_eq!(status.session_count, 1);

        engine
            .decode(&session.session_id, click(0.5, 0.5))
            .expect("the next request loads the decoder again");
        assert_eq!(
            calls.loaded_roles(),
            vec![
                SegmentationModelRole::Encoder,
                SegmentationModelRole::Decoder,
                SegmentationModelRole::Decoder,
            ]
        );
        assert_eq!(calls.encoder_runs.load(Ordering::SeqCst), 1);
        assert_eq!(
            resident_roles(&engine),
            vec![
                SegmentationModelRole::Encoder,
                SegmentationModelRole::Decoder
            ]
        );
    }

    #[test]
    fn load_rejects_a_missing_model_file_and_loads_no_model() {
        for role in SegmentationModelRole::V1_ROLES {
            let mut factory = FakeFactory::new();
            factory.missing_role = Some(role);
            let (engine, calls) = engine_with(factory);
            let err = engine
                .load(&model_directory("a"), "fake")
                .expect_err("missing model file");
            assert!(
                matches!(&err, SegmentationError::ModelNotReady(message) if message.contains(role.as_str()) && message.contains("does not exist")),
                "{err}"
            );
            assert!(!engine.status().expect("status").loaded);
            assert_eq!(calls.loads.load(Ordering::SeqCst), 0);
        }
    }

    #[test]
    fn load_rejects_unsupported_device_and_relative_directory() {
        let (engine, calls) = engine_with(FakeFactory::new());
        assert!(matches!(
            engine.load(&model_directory("a"), "directml"),
            Err(SegmentationError::InvalidInput(_))
        ));
        assert!(matches!(
            engine.load(Path::new("relative/models"), "fake"),
            Err(SegmentationError::InvalidInput(_))
        ));
        assert_eq!(calls.loads.load(Ordering::SeqCst), 0);
    }

    #[test]
    fn start_session_runs_no_model_and_the_first_decode_encodes_once() {
        let (engine, calls) = loaded_engine();
        let session = start(&engine).expect("start");
        assert!(!session.from_cache);
        assert_eq!(calls.loads.load(Ordering::SeqCst), 0);
        assert_eq!(calls.encoder_runs.load(Ordering::SeqCst), 0);
        assert_eq!(calls.head_runs.load(Ordering::SeqCst), 0);
        let status = engine.status().expect("status");
        assert!(status.loaded);
        assert_eq!(status.session_count, 1);
        assert_eq!(status.cached_image_count, 0);
        assert!(status.models.is_empty());
        assert_eq!(status.model_set_id, MODEL_SET_ID);

        for _ in 0..2 {
            engine
                .decode(&session.session_id, click(0.5, 0.5))
                .expect("decode");
        }
        assert_eq!(calls.encoder_runs.load(Ordering::SeqCst), 1);
        assert_eq!(
            resident_roles(&engine),
            vec![
                SegmentationModelRole::Encoder,
                SegmentationModelRole::Decoder
            ]
        );
        let decoder_calls = calls.decoder_calls.lock().expect("decoder calls");
        assert_eq!(decoder_calls.len(), 2);
        assert!(decoder_calls.iter().all(|call| call.encoder_run() == 1));
    }

    #[test]
    fn subject_and_background_load_and_run_only_s3od() {
        let (engine, calls) = loaded_engine();
        *calls.subject_alpha.lock().expect("alpha") = 0.8;
        let session = start(&engine).expect("start");
        let subject = engine
            .run_task(&session.session_id, task(SegmentationTask::Subject))
            .expect("subject");
        assert!(subject.mask.is_some());
        let background = engine
            .run_task(&session.session_id, task(SegmentationTask::Background))
            .expect("background");
        assert!(
            background.mask.is_none(),
            "alpha 0.8 everywhere: no background"
        );
        assert_eq!(background.model_ms, 0);
        assert_eq!(calls.loaded_roles(), vec![SegmentationModelRole::Subject]);
        assert_eq!(
            resident_roles(&engine),
            vec![SegmentationModelRole::Subject]
        );
        assert_eq!(calls.subject_runs.load(Ordering::SeqCst), 1);
        assert_eq!(calls.encoder_runs.load(Ordering::SeqCst), 0);
        assert_eq!(calls.head_runs.load(Ordering::SeqCst), 0);
        assert_eq!(calls.sky_head_runs.load(Ordering::SeqCst), 0);
        assert!(calls.decoder_calls.lock().expect("calls").is_empty());
    }

    #[test]
    fn each_request_loads_the_models_that_it_needs() {
        let people_task = task(SegmentationTask::People);
        let cases: [(&str, Vec<SegmentationModelRole>); 4] = [
            (
                "decode",
                vec![
                    SegmentationModelRole::Encoder,
                    SegmentationModelRole::Decoder,
                ],
            ),
            (
                "sky",
                vec![
                    SegmentationModelRole::Encoder,
                    SegmentationModelRole::SkyHead,
                ],
            ),
            (
                "people",
                vec![
                    SegmentationModelRole::Encoder,
                    SegmentationModelRole::Head,
                    SegmentationModelRole::Subject,
                ],
            ),
            (
                "person",
                vec![
                    SegmentationModelRole::Encoder,
                    SegmentationModelRole::Head,
                    SegmentationModelRole::Subject,
                ],
            ),
        ];
        for (request, roles) in cases {
            let (engine, calls) = loaded_engine();
            set_head(&calls, two_people_head());
            *calls.subject_alpha.lock().expect("alpha") = 0.8;
            let session = start_pattern(&engine, "").expect("start");
            let id = &session.session_id;
            match request {
                "decode" => drop(engine.decode(id, click(0.5, 0.5)).expect("decode")),
                "sky" => drop(
                    engine
                        .run_task(id, task(SegmentationTask::Sky))
                        .expect("sky"),
                ),
                "people" => drop(engine.run_task(id, people_task.clone()).expect("people")),
                _ => drop(engine.run_task(id, person(0)).expect("person")),
            }
            assert_eq!(calls.loaded_roles(), roles, "{request}");
            assert_eq!(calls.encoder_runs.load(Ordering::SeqCst), 1, "{request}");
        }
    }

    #[test]
    fn switching_tools_reuses_the_embedding_and_the_loaded_models() {
        let (engine, calls) = loaded_engine();
        set_head(&calls, two_people_head());
        *calls.subject_alpha.lock().expect("alpha") = 0.8;
        let session = start_pattern(&engine, "photo-a").expect("start");
        let id = session.session_id.clone();
        engine
            .run_task(&id, task(SegmentationTask::Subject))
            .expect("subject");
        engine.decode(&id, click(0.25, 0.5)).expect("click");
        engine
            .decode(
                &id,
                SegmentationPrompt {
                    prompt_box: Some(PromptBox {
                        x0: 0.1,
                        y0: 0.2,
                        x1: 0.9,
                        y1: 0.8,
                    }),
                    ..Default::default()
                },
            )
            .expect("box");
        engine
            .run_task(&id, task(SegmentationTask::Sky))
            .expect("sky");
        let people = engine
            .run_task(&id, task(SegmentationTask::People))
            .expect("people");
        assert_eq!(people.people.len(), 2);
        engine.run_task(&id, person(1)).expect("person 1");
        engine.end_session(&id).expect("end");
        let reopened = start_key_only(&engine, "photo-a").expect("reopen");
        let subject = engine
            .run_task(&reopened.session_id, task(SegmentationTask::Subject))
            .expect("subject after reopen");
        assert_eq!(subject.model_ms, 0);
        engine
            .decode(&reopened.session_id, click(0.75, 0.5))
            .expect("click after reopen");

        assert_eq!(calls.encoder_runs.load(Ordering::SeqCst), 1);
        assert_eq!(calls.head_runs.load(Ordering::SeqCst), 1);
        assert_eq!(calls.sky_head_runs.load(Ordering::SeqCst), 1);
        // The photo and the crop of person 1.
        assert_eq!(calls.subject_runs.load(Ordering::SeqCst), 2);
        assert_eq!(
            calls.loaded_roles(),
            vec![
                SegmentationModelRole::Subject,
                SegmentationModelRole::Encoder,
                SegmentationModelRole::Decoder,
                SegmentationModelRole::SkyHead,
                SegmentationModelRole::Head,
            ]
        );
    }

    #[test]
    fn unload_waits_for_a_running_model_load() {
        let (engine, calls) = loaded_engine();
        *calls.subject_alpha.lock().expect("alpha") = 0.8;
        let session = start(&engine).expect("start");
        let (started_sender, started) = std::sync::mpsc::channel();
        let (release, release_receiver) = std::sync::mpsc::channel();
        *calls.load_pause.lock().expect("load pause") = Some((started_sender, release_receiver));
        let engine = Arc::new(engine);
        let subject = {
            let engine = engine.clone();
            let id = session.session_id.clone();
            std::thread::spawn(move || engine.run_task(&id, task(SegmentationTask::Subject)))
        };
        started.recv().expect("the S3OD load started");
        let unload = {
            let engine = engine.clone();
            std::thread::spawn(move || engine.unload())
        };
        std::thread::sleep(std::time::Duration::from_millis(100));
        assert!(!unload.is_finished(), "the unload waits for the load");
        release.send(()).expect("release the load");
        let result = subject.join().expect("subject thread").expect("subject");
        assert!(result.mask.is_some());
        unload.join().expect("unload thread").expect("unload");
        let status = engine.status().expect("status");
        assert!(!status.loaded);
        assert!(status.models.is_empty());
        assert_eq!(status.session_count, 0);
        assert!(matches!(
            engine.run_task(&session.session_id, task(SegmentationTask::Subject)),
            Err(SegmentationError::ModelNotReady(_))
        ));
    }

    #[test]
    fn start_session_rejects_invalid_image_without_running_encoder() {
        let (engine, calls) = loaded_engine();
        let short = vec![0u8; 10];
        let long_edge = gray_image(4097, 1);
        let cases = [
            RgbImageView {
                width: 64,
                height: 48,
                rgb8: &short,
            },
            RgbImageView {
                width: 0,
                height: 48,
                rgb8: &short,
            },
            RgbImageView {
                width: 4097,
                height: 1,
                rgb8: &long_edge,
            },
        ];
        for image in cases {
            assert!(matches!(
                engine.start_session(StartSessionRequest {
                    image: Some(image),
                    image_key: "",
                }),
                Err(SegmentationError::InvalidInput(_))
            ));
        }
        assert_eq!(calls.encoder_runs.load(Ordering::SeqCst), 0);
        assert_eq!(engine.status().expect("status").session_count, 0);
    }

    #[test]
    fn start_rejects_invalid_key_and_partial_empty_image() {
        let (engine, calls) = loaded_engine();
        let long_key = "k".repeat(MAX_IMAGE_KEY_BYTES + 1);
        assert!(matches!(
            start_keyed(&engine, &long_key),
            Err(SegmentationError::InvalidInput(_))
        ));
        assert!(matches!(
            start_key_only(&engine, ""),
            Err(SegmentationError::InvalidInput(_))
        ));
        let bytes = vec![0u8; 12];
        assert!(matches!(
            engine.start_session(StartSessionRequest {
                image: Some(RgbImageView {
                    width: 0,
                    height: 0,
                    rgb8: &bytes,
                }),
                image_key: "k",
            }),
            Err(SegmentationError::InvalidInput(_))
        ));
        assert_eq!(calls.encoder_runs.load(Ordering::SeqCst), 0);
        let status = engine.status().expect("status");
        assert_eq!(status.session_count, 0);
        assert_eq!(status.cached_image_count, 0);
    }

    #[test]
    fn start_with_cached_key_skips_encoder_and_shares_embedding() {
        let (engine, calls) = loaded_engine();
        let first = start_keyed(&engine, "photo-a").expect("first start");
        let second = start_keyed(&engine, "photo-a").expect("second start");
        assert!(!first.from_cache);
        assert!(second.from_cache);
        assert_eq!(second.start_ms, 0);
        assert_eq!(calls.encoder_runs.load(Ordering::SeqCst), 0);
        let status = engine.status().expect("status");
        assert_eq!(status.session_count, 2);
        assert_eq!(status.cached_image_count, 1);

        engine
            .decode(&first.session_id, click(0.5, 0.5))
            .expect("decode first");
        engine
            .decode(&second.session_id, click(0.5, 0.5))
            .expect("decode second");
        assert_eq!(calls.encoder_runs.load(Ordering::SeqCst), 1);
        let decoder_calls = calls.decoder_calls.lock().expect("decoder calls");
        assert!(Arc::ptr_eq(
            &decoder_calls[0].features,
            &decoder_calls[1].features
        ));
    }

    #[test]
    fn key_only_start_reports_image_not_cached_without_encoder() {
        let (engine, calls) = loaded_engine();
        assert!(matches!(
            start_key_only(&engine, "photo-a"),
            Err(SegmentationError::ImageNotCached(_))
        ));
        assert_eq!(calls.encoder_runs.load(Ordering::SeqCst), 0);
        assert_eq!(engine.status().expect("status").session_count, 0);
    }

    #[test]
    fn key_only_start_hits_after_session_end() {
        let (engine, calls) = loaded_engine();
        let first = start_keyed(&engine, "photo-a").expect("start");
        assert!(engine.end_session(&first.session_id).expect("end"));
        let cached = start_key_only(&engine, "photo-a").expect("cached start");
        assert!(cached.from_cache);
        assert_eq!((first.image_width, first.image_height), (64, 48));
        assert_eq!((cached.image_width, cached.image_height), (64, 48));
        assert_eq!(calls.encoder_runs.load(Ordering::SeqCst), 0);
        engine
            .decode(&cached.session_id, click(0.5, 0.5))
            .expect("decode");
        assert_eq!(
            calls.decoder_calls.lock().expect("decoder calls")[0].encoder_run(),
            1
        );
    }

    #[test]
    fn cache_evicts_fifth_key() {
        let (engine, calls) = loaded_engine();
        for index in 1..=IMAGE_EMBEDDING_CACHE_CAPACITY + 1 {
            let session = start_keyed(&engine, &format!("k{index}")).expect("start");
            engine.end_session(&session.session_id).expect("end");
        }
        assert_eq!(
            engine.status().expect("status").cached_image_count,
            IMAGE_EMBEDDING_CACHE_CAPACITY
        );
        assert!(matches!(
            start_key_only(&engine, "k1"),
            Err(SegmentationError::ImageNotCached(_))
        ));
        for index in 2..=IMAGE_EMBEDDING_CACHE_CAPACITY + 1 {
            let session = start_key_only(&engine, &format!("k{index}")).expect("cached start");
            assert!(session.from_cache);
            engine.end_session(&session.session_id).expect("end");
        }
        // A start runs no model.
        assert_eq!(calls.encoder_runs.load(Ordering::SeqCst), 0);
    }

    #[test]
    fn unload_and_model_change_clear_cached_images() {
        let (engine, _calls) = loaded_engine();
        start_keyed(&engine, "photo-a").expect("start");
        engine.unload().expect("unload");
        assert_eq!(engine.status().expect("status").cached_image_count, 0);
        engine.load(&model_directory("a"), "fake").expect("load");
        assert!(matches!(
            start_key_only(&engine, "photo-a"),
            Err(SegmentationError::ImageNotCached(_))
        ));

        start_keyed(&engine, "photo-b").expect("start");
        engine
            .load(&model_directory("a"), "fake")
            .expect("same load");
        assert_eq!(engine.status().expect("status").cached_image_count, 1);
        engine
            .load(&model_directory("b"), "fake")
            .expect("other directory");
        let status = engine.status().expect("status");
        assert_eq!(status.cached_image_count, 0);
        assert_eq!(status.session_count, 0);
        assert!(matches!(
            start_key_only(&engine, "photo-b"),
            Err(SegmentationError::ImageNotCached(_))
        ));
    }

    #[test]
    fn session_limit_rejects_fifth_session() {
        let (engine, _calls) = loaded_engine();
        for _ in 0..MAX_SESSIONS {
            start_keyed(&engine, "photo-a").expect("start within the limit");
        }
        assert!(matches!(
            start_keyed(&engine, "photo-a"),
            Err(SegmentationError::InvalidInput(_))
        ));
        assert_eq!(engine.status().expect("status").session_count, MAX_SESSIONS);
    }

    #[test]
    fn same_load_request_keeps_models_and_sessions() {
        let (engine, calls) = loaded_engine();
        let session = start(&engine).expect("start");
        engine
            .decode(&session.session_id, click(0.5, 0.5))
            .expect("decode");
        engine
            .load(&model_directory("a"), "fake")
            .expect("same load");
        assert_eq!(calls.loads.load(Ordering::SeqCst), 2);
        assert_eq!(resident_roles(&engine).len(), 2);
        assert_eq!(engine.status().expect("status").session_count, 1);
        engine
            .decode(&session.session_id, click(0.5, 0.5))
            .expect("decode after the same load");
        assert_eq!(calls.loads.load(Ordering::SeqCst), 2);
        assert_eq!(calls.encoder_runs.load(Ordering::SeqCst), 1);
    }

    #[test]
    fn load_with_other_directory_ends_sessions_and_unloads_the_models() {
        let (engine, calls) = loaded_engine();
        let session = start(&engine).expect("start");
        engine
            .decode(&session.session_id, click(0.5, 0.5))
            .expect("decode");
        engine
            .load(&model_directory("b"), "fake")
            .expect("other directory");
        let status = engine.status().expect("status");
        assert_eq!(status.session_count, 0);
        assert!(status.models.is_empty());
        let session = start(&engine).expect("start");
        engine
            .decode(&session.session_id, click(0.5, 0.5))
            .expect("decode with the other directory");
        assert_eq!(calls.loads.load(Ordering::SeqCst), 4);
        engine
            .load(&model_directory("b"), "fake:other")
            .expect("other device");
        assert!(resident_roles(&engine).is_empty());
        assert_eq!(engine.status().expect("status").device, "fake:other");
        assert_eq!(calls.loads.load(Ordering::SeqCst), 4);
    }

    #[test]
    fn unload_ends_sessions_and_is_idempotent() {
        let (engine, _calls) = loaded_engine();
        let session = start(&engine).expect("start");
        engine.unload().expect("unload");
        engine.unload().expect("second unload");
        let status = engine.status().expect("status");
        assert!(!status.loaded);
        assert_eq!(status.session_count, 0);
        assert!(matches!(
            engine.decode(&session.session_id, click(0.5, 0.5)),
            Err(SegmentationError::ModelNotReady(_))
        ));
    }

    #[test]
    fn end_unknown_session_returns_false() {
        let (engine, _calls) = loaded_engine();
        let session = start(&engine).expect("start");
        assert!(!engine.end_session("missing").expect("end"));
        assert!(engine.end_session(&session.session_id).expect("end"));
        assert!(!engine.end_session(&session.session_id).expect("end again"));
    }

    #[test]
    fn decode_passes_embedding_and_mask_input_to_decoder() {
        let (engine, calls) = loaded_engine();
        let session = start(&engine).expect("start");
        let mut mask_input = vec![-1.0f32; LOGIT_SIZE * LOGIT_SIZE];
        mask_input[5] = 7.0;
        let prompt = SegmentationPrompt {
            points: vec![
                PromptPoint {
                    x: 0.25,
                    y: 0.5,
                    label: PointLabel::Add,
                },
                PromptPoint {
                    x: 0.75,
                    y: 0.5,
                    label: PointLabel::Subtract,
                },
            ],
            prompt_box: Some(PromptBox {
                x0: 0.1,
                y0: 0.2,
                x1: 0.9,
                y1: 0.8,
            }),
            mask_input: mask_input.clone(),
        };
        let result = engine.decode(&session.session_id, prompt).expect("decode");
        let decoder_calls = calls.decoder_calls.lock().expect("decoder calls");
        let call = &decoder_calls[0];
        assert_eq!(call.encoder_run(), 1);
        assert_eq!(call.prompt.point_coords.shape(), &[1, 4, 2]);
        assert_eq!(call.prompt.point_count(), 4);
        assert_eq!(call.prompt.point_labels.data(), &[2.0, 3.0, 1.0, 0.0]);
        assert_eq!(call.prompt.mask_input.shape(), &MASK_INPUT_SHAPE);
        assert_eq!(call.prompt.mask_input.data(), mask_input.as_slice());
        assert_eq!(call.prompt.has_mask_input.data(), &[1.0]);
        // A box selects one mask; the fake token 0 is stable, so it is selected.
        assert_eq!(result.masks.masks.len(), 1);
        assert_eq!(result.masks.masks[0].token, 0);
        assert_eq!(result.masks.masks[0].area as usize, FAKE_TOKEN_AREAS[0]);
    }

    #[test]
    fn decode_click_without_mask_input_returns_three_levels() {
        let (engine, calls) = loaded_engine();
        let session = start(&engine).expect("start");
        let result = engine
            .decode(&session.session_id, click(0.5, 0.5))
            .expect("decode");
        let tokens: Vec<u32> = result.masks.masks.iter().map(|level| level.token).collect();
        assert_eq!(tokens, vec![1, 3, 2]);
        assert_eq!(result.masks.selected_index, 2);
        let decoder_calls = calls.decoder_calls.lock().expect("decoder calls");
        assert_eq!(decoder_calls[0].prompt.has_mask_input.data(), &[0.0]);
        assert!(
            decoder_calls[0]
                .prompt
                .mask_input
                .data()
                .iter()
                .all(|value| *value == 0.0)
        );
    }

    #[test]
    fn decode_unknown_session_reports_session_not_found() {
        let (engine, _calls) = loaded_engine();
        assert!(matches!(
            engine.decode("missing", click(0.5, 0.5)),
            Err(SegmentationError::SessionNotFound(_))
        ));
        assert!(matches!(
            engine.decode("missing", SegmentationPrompt::default()),
            Err(SegmentationError::InvalidInput(_))
        ));
    }

    fn task(task: SegmentationTask) -> TaskRequest {
        TaskRequest {
            task,
            person_index: None,
        }
    }

    fn person(index: u32) -> TaskRequest {
        TaskRequest {
            task: SegmentationTask::Person,
            person_index: Some(index),
        }
    }

    /// A head output with the sky and person presence logits, a sky region of 4 cells, and person
    /// centers at the given (row, column) cells with their center logits; each box is 4 x 8 cells.
    fn head_output(presence: [f32; 2], persons: &[(usize, usize, f32)]) -> HeadOutput {
        let plane = HEAD_GRID * HEAD_GRID;
        let mut head = empty_head_output();
        let mut sky = vec![-10.0f32; plane];
        sky[..4].fill(5.0);
        head.sky_logits = TensorF32::new(SKY_LOGITS_SHAPE.to_vec(), sky).unwrap();
        let mut center = vec![-10.0f32; plane];
        let mut log_size = vec![0.0f32; 2 * plane];
        for &(row, column, logit) in persons {
            let cell = row * HEAD_GRID + column;
            center[cell] = logit;
            log_size[cell] = 4f32.ln();
            log_size[plane + cell] = 8f32.ln();
        }
        head.center_logits = TensorF32::new(CENTER_LOGITS_SHAPE.to_vec(), center).unwrap();
        head.center_offset = TensorF32::zeros(CENTER_OFFSET_SHAPE.to_vec());
        head.log_size = TensorF32::new(LOG_SIZE_SHAPE.to_vec(), log_size).unwrap();
        head.presence_logits =
            TensorF32::new(PRESENCE_LOGITS_SHAPE.to_vec(), presence.to_vec()).unwrap();
        head
    }

    fn set_head(calls: &FakeCalls, head: HeadOutput) {
        *calls.head_output.lock().expect("head output") = Some(head);
    }

    /// Two people with the person presence above its threshold: person 0 centered on the head grid
    /// cell (row 10, column 10), person 1 on (row 40, column 20), each 4 x 8 cells.
    fn two_people_head() -> HeadOutput {
        head_output([-5.0, 5.0], &[(40, 20, 2.0), (10, 10, 3.0)])
    }

    /// A 640 x 480 RGB8 image whose pixels differ: (x mod 251, y mod 251, (x + y) mod 251).
    fn pattern_image() -> Vec<u8> {
        (0..480usize)
            .flat_map(|y| {
                (0..640usize)
                    .flat_map(move |x| [(x % 251) as u8, (y % 251) as u8, ((x + y) % 251) as u8])
            })
            .collect()
    }

    fn start_pattern(
        engine: &SegmentationEngine,
        image_key: &str,
    ) -> Result<StartedSession, SegmentationError> {
        let pixels = pattern_image();
        engine.start_session(StartSessionRequest {
            image: Some(RgbImageView {
                width: 640,
                height: 480,
                rgb8: &pixels,
            }),
            image_key,
        })
    }

    /// The crop rectangles of `two_people_head` on the 640 x 480 image (SM3.D decision E3): the
    /// box of person 0 is x 8 to 12 cells (0.125 to 0.1875) and y 6 to 14 cells (0.09375 to
    /// 0.21875), widened by 0.00625 and 0.0125; person 1 is x 18 to 22 and y 36 to 44 cells.
    const PERSON_RECTS: [PixelRect; 2] = [
        PixelRect {
            x0: 76,
            y0: 39,
            x1: 124,
            y1: 111,
        },
        PixelRect {
            x0: 176,
            y0: 264,
            x1: 224,
            y1: 336,
        },
    ];

    fn entry_of(engine: &SegmentationEngine, session_id: &str) -> Arc<ImageEntry> {
        engine.session_entry(session_id).expect("session entry")
    }

    fn alpha_of(result: &TaskResult) -> (&[f32], MaskBox) {
        let TaskMaskValues::Alpha { values, mask_box } =
            &result.mask.as_ref().expect("mask").values;
        (values, *mask_box)
    }

    /// A model directory with the head thresholds and, when @p model_set is set, that
    /// `model_set.json` text.
    fn directory_with_model_set(model_set: Option<&str>) -> PathBuf {
        let directory = std::env::temp_dir().join(format!(
            "alcedo-segmentation-model-set-{}",
            uuid::Uuid::new_v4()
        ));
        std::fs::create_dir_all(&directory).expect("create directory");
        std::fs::write(directory.join(HEAD_THRESHOLDS_FILE), FAKE_HEAD_THRESHOLDS)
            .expect("write thresholds");
        if let Some(text) = model_set {
            std::fs::write(directory.join(MODEL_SET_FILE), text).expect("write model set");
        }
        directory
    }

    #[test]
    fn load_rejects_missing_model_set_file_and_loads_no_model() {
        let (engine, calls) = engine_with(FakeFactory::new());
        let directory = directory_with_model_set(None);
        let err = engine
            .load(&directory, "fake")
            .expect_err("no model_set.json");
        assert!(
            matches!(&err, SegmentationError::ModelNotReady(message) if message.contains(MODEL_SET_FILE) && message.contains("cannot be read")),
            "{err}"
        );
        assert!(!engine.status().expect("status").loaded);
        assert_eq!(
            calls.loads.load(Ordering::SeqCst),
            0,
            "no model file was opened"
        );
        std::fs::remove_dir_all(&directory).expect("remove directory");
    }

    #[test]
    fn load_rejects_model_set_version_outside_the_supported_range() {
        assert_eq!(
            (MODEL_SET_MINIMUM_VERSION, MODEL_SET_MAXIMUM_VERSION),
            (1, 2)
        );
        let (engine, calls) = engine_with(FakeFactory::new());
        let directory = directory_with_model_set(Some(&model_set_json(3)));
        let err = engine.load(&directory, "fake").expect_err("version 3");
        assert!(
            matches!(&err, SegmentationError::ModelNotReady(message) if message.contains("version 3") && message.contains("versions 1 to 2")),
            "{err}"
        );
        assert!(!engine.status().expect("status").loaded);
        assert_eq!(
            calls.loads.load(Ordering::SeqCst),
            0,
            "no model file was opened"
        );
        std::fs::remove_dir_all(&directory).expect("remove directory");

        // Another package, another kind, and a version that is not a positive integer.
        for text in [
            r#"{"schema": 1, "kind": "alcedo-ai-model-set", "id": "other", "model_set_version": 1}"#,
            r#"{"schema": 1, "kind": "other", "id": "alcedo-ai-mask", "model_set_version": 1}"#,
            r#"{"schema": 1, "kind": "alcedo-ai-model-set", "id": "alcedo-ai-mask", "model_set_version": 0}"#,
            "not json",
        ] {
            let directory = directory_with_model_set(Some(text));
            assert!(
                matches!(engine.load(&directory, "fake"), Err(SegmentationError::ModelNotReady(message)) if message.contains("is not valid")),
                "{text}"
            );
            std::fs::remove_dir_all(&directory).expect("remove directory");
        }

        // A supported version loads.
        let directory = directory_with_model_set(Some(&model_set_json(1)));
        engine.load(&directory, "fake").expect("version 1 loads");
        assert!(engine.status().expect("status").loaded);
        engine.unload().expect("unload");
        std::fs::remove_dir_all(&directory).expect("remove directory");
    }

    #[test]
    fn load_reports_no_resident_model_and_fails_without_thresholds() {
        let (engine, calls) = loaded_engine();
        assert!(resident_roles(&engine).is_empty());
        assert_eq!(calls.loads.load(Ordering::SeqCst), 0);

        let empty = std::env::temp_dir().join(format!(
            "alcedo-segmentation-no-thresholds-{}",
            uuid::Uuid::new_v4()
        ));
        std::fs::create_dir_all(&empty).expect("create directory");
        std::fs::write(empty.join(MODEL_SET_FILE), model_set_json(1)).expect("write model set");
        let err = engine.load(&empty, "fake").expect_err("no thresholds");
        assert!(
            matches!(&err, SegmentationError::ModelNotReady(message) if message.contains(HEAD_THRESHOLDS_FILE)),
            "{err}"
        );
        assert!(!engine.status().expect("status").loaded);
        std::fs::remove_dir_all(&empty).expect("remove directory");
    }

    fn people_of(entry: &ImageEntry) -> Arc<PeopleResult> {
        entry
            .people
            .lock()
            .expect("people slot")
            .clone()
            .expect("People list")
    }

    #[test]
    fn people_request_runs_head_and_cuts_person_crops() {
        let (engine, calls) = loaded_engine();
        set_head(&calls, two_people_head());
        let session = start_pattern(&engine, "").expect("start");
        assert_eq!(calls.head_runs.load(Ordering::SeqCst), 0);
        let entry = entry_of(&engine, &session.session_id);
        assert!(entry.people.lock().expect("people slot").is_none());
        engine
            .run_task(&session.session_id, task(SegmentationTask::People))
            .expect("people");
        assert_eq!(calls.head_runs.load(Ordering::SeqCst), 1);
        assert_eq!(calls.subject_runs.load(Ordering::SeqCst), 1);
        let result = people_of(&entry);
        let people = &result.list;
        assert!(people.message.is_empty());
        // Left to right: person 0 (column 10) before person 1 (column 20).
        let rects: Vec<PixelRect> = people.persons.iter().map(|crop| crop.rect).collect();
        assert_eq!(rects, PERSON_RECTS.to_vec());
        assert_eq!(result.person_alphas.len(), 2);
        let pixels = pattern_image();
        for crop in &people.persons {
            // Crops of at most 1024 px keep their pixels.
            assert_eq!((crop.image.width, crop.image.height), (48, 72));
            let (x, y) = (crop.rect.x0, crop.rect.y0);
            assert_eq!(&crop.image.rgb8[..3], &pixels[(y * 640 + x) * 3..][..3]);
        }
    }

    #[test]
    fn people_request_without_people_keeps_no_crops() {
        let (engine, calls) = loaded_engine();
        let session = start(&engine).expect("start");
        let result = engine
            .run_task(&session.session_id, task(SegmentationTask::People))
            .expect("people");
        let entry = entry_of(&engine, &session.session_id);
        assert!(people_of(&entry).list.persons.is_empty());
        assert!(people_of(&entry).person_alphas.is_empty());
        assert!(result.mask.is_none());
        assert!(result.people.is_empty());
        assert!(
            result
                .message
                .starts_with("No people found: person presence"),
            "{}",
            result.message
        );
        assert!(result.presence_threshold > 0.53 && result.presence_threshold < 0.54);
        assert_eq!(calls.subject_runs.load(Ordering::SeqCst), 0);
        assert_eq!(calls.decoder_calls.lock().expect("calls").len(), 0);
    }

    #[test]
    fn head_failure_fails_people_and_keeps_no_people_list() {
        let (engine, calls) = loaded_engine();
        set_head(&calls, two_people_head());
        calls.head_failures.store(1, Ordering::SeqCst);
        let session = start_pattern(&engine, "photo-a").expect("start");
        assert!(matches!(
            engine.run_task(&session.session_id, task(SegmentationTask::People)),
            Err(SegmentationError::Inference(message)) if message.contains("fake head run failed")
        ));
        let entry = entry_of(&engine, &session.session_id);
        assert!(entry.people.lock().expect("people slot").is_none());
        assert_eq!(engine.status().expect("status").cached_image_count, 1);
        let result = engine
            .run_task(&session.session_id, task(SegmentationTask::People))
            .expect("people after the failure");
        assert_eq!(result.people.len(), 2);
        assert_eq!(calls.head_runs.load(Ordering::SeqCst), 2);
        assert_eq!(calls.encoder_runs.load(Ordering::SeqCst), 1);
    }

    /// A sky alpha of the fake sky head whose first @p inside values are 0.9; the others are 0.2.
    fn sky_alpha_with_inside(inside: usize) -> Vec<f32> {
        let mut alpha = vec![0.2f32; SKY_ALPHA_SIZE * SKY_ALPHA_SIZE];
        alpha[..inside].fill(0.9);
        alpha
    }

    fn set_sky_alpha(calls: &FakeCalls, alpha: Vec<f32>) {
        *calls.sky_alpha.lock().expect("sky alpha") = Some(alpha);
    }

    #[test]
    fn run_task_sky_returns_sky_head_alpha_of_whole_image_without_decoder() {
        let (engine, calls) = loaded_engine();
        // A sky head alpha with 2 rows inside; the people and sky head sky presence is high, but
        // the sky head does not use it.
        set_head(&calls, head_output([5.0, -5.0], &[]));
        set_sky_alpha(&calls, sky_alpha_with_inside(2 * SKY_ALPHA_SIZE));
        let session = start_pattern(&engine, "").expect("start");
        assert_eq!(calls.sky_head_runs.load(Ordering::SeqCst), 0);
        let result = engine
            .run_task(&session.session_id, task(SegmentationTask::Sky))
            .expect("sky");
        assert!(result.message.is_empty(), "{}", result.message);
        let mask = result.mask.as_ref().expect("sky mask");
        // The grid is the 1024 x 1024 stretched image, not the 640 x 480 session image.
        assert_eq!(
            (mask.width, mask.height),
            (SKY_ALPHA_SIZE as u32, SKY_ALPHA_SIZE as u32)
        );
        let (values, mask_box) = alpha_of(&result);
        assert_eq!(values, sky_alpha_with_inside(2 * SKY_ALPHA_SIZE).as_slice());
        assert_eq!(mask_box, MaskBox::FULL_IMAGE);
        assert_eq!(result.mask_area, 2 * SKY_ALPHA_SIZE as u32);
        assert_eq!(result.presence, 2.0 / SKY_ALPHA_SIZE as f32);
        assert_eq!(result.presence_threshold, task_masks::SKY_FOUND_SHARE);
        assert_eq!(calls.sky_head_runs.load(Ordering::SeqCst), 1);
        assert_eq!(calls.decoder_calls.lock().expect("calls").len(), 0);
        // The sky head reads the encoder input of the session image.
        let encoder_input = sam2::preprocess_image(&pattern_image(), 640, 480).expect("input");
        assert_eq!(
            calls
                .sky_head_first_inputs
                .lock()
                .expect("inputs")
                .as_slice(),
            &[encoder_input.data()[0]]
        );
    }

    #[test]
    fn run_task_sky_head_not_found_below_sky_found_share() {
        let (engine, calls) = loaded_engine();
        let plane = SKY_ALPHA_SIZE * SKY_ALPHA_SIZE;
        // The smallest inside count that reaches the share, and one value less.
        let found_count = (task_masks::SKY_FOUND_SHARE * plane as f32).ceil() as usize;
        set_sky_alpha(&calls, sky_alpha_with_inside(found_count - 1));
        let session = start(&engine).expect("start");
        let result = engine
            .run_task(&session.session_id, task(SegmentationTask::Sky))
            .expect("sky below the share");
        assert!(result.mask.is_none());
        assert_eq!(result.mask_area, 0);
        assert!(result.presence < result.presence_threshold);
        assert!(
            result
                .message
                .starts_with("No sky found: the sky alpha reaches"),
            "{}",
            result.message
        );

        set_sky_alpha(&calls, sky_alpha_with_inside(found_count));
        let session = start(&engine).expect("second image");
        let result = engine
            .run_task(&session.session_id, task(SegmentationTask::Sky))
            .expect("sky at the share");
        assert!(result.mask.is_some(), "{}", result.message);
        assert_eq!(result.mask_area, found_count as u32);
        assert!(result.presence >= result.presence_threshold);
    }

    #[test]
    fn run_task_sky_head_runs_once_per_image_entry() {
        let (engine, calls) = loaded_engine();
        set_sky_alpha(&calls, sky_alpha_with_inside(4 * SKY_ALPHA_SIZE));
        let session = start_keyed(&engine, "photo-a").expect("start");
        let first = engine
            .run_task(&session.session_id, task(SegmentationTask::Sky))
            .expect("sky");
        engine.end_session(&session.session_id).expect("end");
        let cached = start_key_only(&engine, "photo-a").expect("cached start");
        let second = engine
            .run_task(&cached.session_id, task(SegmentationTask::Sky))
            .expect("cached sky");
        assert_eq!(second.model_ms, 0);
        assert_eq!(second.mask, first.mask);
        assert_eq!(calls.sky_head_runs.load(Ordering::SeqCst), 1);
    }

    #[test]
    fn sky_head_failure_reports_error_and_keeps_no_sky_result() {
        let (engine, calls) = loaded_engine();
        set_sky_alpha(&calls, sky_alpha_with_inside(4 * SKY_ALPHA_SIZE));
        calls.sky_head_failures.store(1, Ordering::SeqCst);
        let session = start(&engine).expect("start");
        assert!(matches!(
            engine.run_task(&session.session_id, task(SegmentationTask::Sky)),
            Err(SegmentationError::Inference(message)) if message.contains("fake sky head run failed")
        ));
        let entry = entry_of(&engine, &session.session_id);
        assert!(entry.sky.lock().expect("sky slot").is_none());
        let result = engine
            .run_task(&session.session_id, task(SegmentationTask::Sky))
            .expect("second sky request");
        assert!(result.mask.is_some());
        assert_eq!(calls.sky_head_runs.load(Ordering::SeqCst), 2);
    }

    #[test]
    fn image_entry_keeps_encoder_input_for_sky_head() {
        let (engine, _calls) = loaded_engine();
        let session = start(&engine).expect("start");
        let entry = entry_of(&engine, &session.session_id);
        assert!(entry.encoded.lock().expect("encoded slot").is_none());
        engine
            .run_task(&session.session_id, task(SegmentationTask::Sky))
            .expect("sky");
        let encoded = entry
            .encoded
            .lock()
            .expect("encoded slot")
            .clone()
            .expect("encoded image");
        let pixels = gray_image(64, 48);
        assert_eq!(
            encoded.encoder_input,
            sam2::preprocess_image(&pixels, 64, 48).expect("input")
        );
    }

    #[test]
    fn run_task_people_returns_subject_alpha_and_list_without_decoder() {
        let (engine, calls) = loaded_engine();
        set_head(&calls, two_people_head());
        *calls.subject_alpha.lock().expect("alpha") = 0.8;
        let session = start_pattern(&engine, "").expect("start");
        let result = engine
            .run_task(&session.session_id, task(SegmentationTask::People))
            .expect("people");
        assert!(result.message.is_empty(), "{}", result.message);
        let mask = result.mask.as_ref().expect("people mask");
        // The 640 x 480 image resized to a long edge of 1024.
        assert_eq!((mask.width, mask.height), (1024, 768));
        let (values, mask_box) = alpha_of(&result);
        assert_eq!(mask_box, MaskBox::FULL_IMAGE);
        assert!(values.iter().all(|value| *value == 0.8));
        assert_eq!(result.mask_area, 1024 * 768);
        assert_eq!(result.subject_score, 0.95);
        assert!(result.presence >= result.presence_threshold);
        assert_eq!(result.people.len(), 2);
        // Person 0: x 8 to 12 cells.
        assert_eq!(
            (result.people[0].x0, result.people[0].x1),
            (8.0 / 64.0, 12.0 / 64.0)
        );
        assert!(
            result
                .people
                .iter()
                .all(|entry| entry.subject_fraction == 1.0 && entry.in_subject)
        );
        assert_eq!(calls.decoder_calls.lock().expect("calls").len(), 0);
        assert_eq!(calls.subject_runs.load(Ordering::SeqCst), 1);
    }

    #[test]
    fn run_task_people_shares_subject_alpha_with_subject_and_background() {
        let (engine, calls) = loaded_engine();
        set_head(&calls, two_people_head());
        *calls.subject_alpha.lock().expect("alpha") = 0.7;
        let session = start_pattern(&engine, "").expect("start");
        let subject = engine
            .run_task(&session.session_id, task(SegmentationTask::Subject))
            .expect("subject");
        engine
            .run_task(&session.session_id, task(SegmentationTask::Background))
            .expect("background");
        let people = engine
            .run_task(&session.session_id, task(SegmentationTask::People))
            .expect("people");
        assert_eq!(calls.subject_runs.load(Ordering::SeqCst), 1);
        // People runs the head for its list and reuses the Subject alpha.
        assert_eq!(calls.head_runs.load(Ordering::SeqCst), 1);
        assert_eq!(alpha_of(&people), alpha_of(&subject));
    }

    #[test]
    fn run_task_people_found_when_subject_alpha_is_empty() {
        let (engine, calls) = loaded_engine();
        set_head(&calls, two_people_head());
        *calls.subject_alpha.lock().expect("alpha") = 0.2;
        let session = start_pattern(&engine, "").expect("start");
        let result = engine
            .run_task(&session.session_id, task(SegmentationTask::People))
            .expect("people");
        assert!(result.mask.is_some());
        assert!(result.message.is_empty());
        assert_eq!(result.mask_area, 0);
        assert_eq!(result.people.len(), 2);
        assert!(
            result
                .people
                .iter()
                .all(|entry| entry.subject_fraction == 0.0 && !entry.in_subject)
        );
    }

    #[test]
    fn run_task_people_keeps_best_box_below_list_threshold() {
        let (engine, calls) = loaded_engine();
        // sigmoid(-0.8) = 0.310 is below the list threshold 0.3132.
        set_head(
            &calls,
            head_output([-5.0, 5.0], &[(10, 10, -0.8), (40, 40, -1.5)]),
        );
        let session = start(&engine).expect("start");
        let result = engine
            .run_task(&session.session_id, task(SegmentationTask::People))
            .expect("people");
        assert_eq!(result.people.len(), 1);
        assert!((result.people[0].score - task_masks::sigmoid(-0.8)).abs() < 1e-6);
        assert!(result.mask.is_some());
        assert_eq!(
            people_of(&entry_of(&engine, &session.session_id))
                .list
                .persons
                .len(),
            1
        );
    }

    #[test]
    fn run_task_person_runs_s3od_once_per_person() {
        let (engine, calls) = loaded_engine();
        set_head(&calls, two_people_head());
        *calls.subject_alpha.lock().expect("alpha") = 0.8;
        let session = start_pattern(&engine, "").expect("start");
        engine
            .run_task(&session.session_id, task(SegmentationTask::People))
            .expect("people");
        assert_eq!(calls.subject_runs.load(Ordering::SeqCst), 1);
        let first = engine
            .run_task(&session.session_id, person(1))
            .expect("person 1");
        let second = engine
            .run_task(&session.session_id, person(1))
            .expect("person 1 again");
        assert_eq!(second.model_ms, 0);
        assert_eq!(alpha_of(&second), alpha_of(&first));
        engine
            .run_task(&session.session_id, person(0))
            .expect("person 0");
        assert_eq!(calls.subject_runs.load(Ordering::SeqCst), 3);
        // The S3OD inputs of the photo, person 1, and person 0 differ.
        let inputs = calls.subject_center_inputs.lock().expect("inputs").clone();
        assert_eq!(inputs.len(), 3);
        assert!(
            inputs[0] != inputs[1] && inputs[0] != inputs[2] && inputs[1] != inputs[2],
            "{inputs:?}"
        );
        // The People list of a Person result carries the stored Subject fractions.
        assert!(first.people.iter().all(|entry| entry.in_subject));
        assert_eq!(first.subject_score, 0.95);
        assert!(first.message.is_empty());
    }

    #[test]
    fn run_task_person_returns_crop_grid_and_mask_box() {
        let (engine, calls) = loaded_engine();
        set_head(&calls, two_people_head());
        *calls.subject_alpha.lock().expect("alpha") = 0.9;
        let session = start_pattern(&engine, "").expect("start");
        let result = engine
            .run_task(&session.session_id, person(0))
            .expect("person 0");
        let mask = result.mask.as_ref().expect("person mask");
        // The 48 x 72 crop resized to a long edge of 1024: 683 x 1024 (682.67 rounded).
        assert_eq!((mask.width, mask.height), (683, 1024));
        let (values, mask_box) = alpha_of(&result);
        assert_eq!(values.len(), 683 * 1024);
        assert_eq!(
            mask_box,
            MaskBox {
                x0: 76.0 / 640.0,
                y0: 39.0 / 480.0,
                x1: 124.0 / 640.0,
                y1: 111.0 / 480.0,
            }
        );
        assert_eq!(result.mask_area, 683 * 1024);
        // No Subject result yet: the People list has no fractions.
        assert_eq!(result.people.len(), 2);
        assert!(
            result
                .people
                .iter()
                .all(|entry| entry.subject_fraction == 0.0 && !entry.in_subject)
        );
        assert_eq!(calls.subject_runs.load(Ordering::SeqCst), 1);
    }

    #[test]
    fn run_task_person_not_found_when_crop_alpha_below_half() {
        let (engine, calls) = loaded_engine();
        set_head(&calls, two_people_head());
        *calls.subject_alpha.lock().expect("alpha") = 0.49;
        let session = start_pattern(&engine, "").expect("start");
        for _ in 0..2 {
            let result = engine
                .run_task(&session.session_id, person(1))
                .expect("person 1");
            assert!(result.mask.is_none());
            assert_eq!(
                result.message,
                "No person found in the crop of person 1: no alpha value reaches 0.5 (S3OD score 0.950)."
            );
            assert_eq!(result.mask_area, 0);
            assert_eq!(result.subject_score, 0.95);
        }
        assert_eq!(calls.subject_runs.load(Ordering::SeqCst), 1);
    }

    #[test]
    fn run_task_person_failure_keeps_no_alpha() {
        let (engine, calls) = loaded_engine();
        set_head(&calls, two_people_head());
        *calls.subject_alpha.lock().expect("alpha") = 0.8;
        calls.subject_failures.store(1, Ordering::SeqCst);
        let session = start_pattern(&engine, "").expect("start");
        assert!(matches!(
            engine.run_task(&session.session_id, person(0)),
            Err(SegmentationError::Inference(message)) if message.contains("fake S3OD run failed")
        ));
        let result = engine
            .run_task(&session.session_id, person(0))
            .expect("person 0 after the failure");
        assert!(result.mask.is_some());
        assert_eq!(calls.subject_runs.load(Ordering::SeqCst), 2);
    }

    #[test]
    fn run_task_rejects_person_index_rules() {
        let (engine, calls) = loaded_engine();
        set_head(&calls, two_people_head());
        let session = start_pattern(&engine, "").expect("start");
        let requests = [
            TaskRequest {
                task: SegmentationTask::Person,
                person_index: None,
            },
            TaskRequest {
                task: SegmentationTask::Sky,
                person_index: Some(0),
            },
            TaskRequest {
                task: SegmentationTask::People,
                person_index: Some(0),
            },
            person(5),
        ];
        for request in requests {
            assert!(
                matches!(
                    engine.run_task(&session.session_id, request.clone()),
                    Err(SegmentationError::InvalidInput(_))
                ),
                "{request:?}"
            );
        }
        assert!(matches!(
            engine.run_task(&session.session_id, person(2)),
            Err(SegmentationError::InvalidInput(message)) if message.contains("2 people")
        ));
        // A person index on another task fails before the session lookup.
        assert!(matches!(
            engine.run_task(
                "missing",
                TaskRequest {
                    task: SegmentationTask::Subject,
                    person_index: Some(0),
                }
            ),
            Err(SegmentationError::InvalidInput(_))
        ));
        assert_eq!(calls.subject_runs.load(Ordering::SeqCst), 0);
        assert_eq!(calls.decoder_calls.lock().expect("calls").len(), 0);
        assert_eq!(calls.head_runs.load(Ordering::SeqCst), 1);
    }

    #[test]
    fn run_task_rejects_invalid_task_and_index() {
        let (engine, calls) = loaded_engine();
        set_head(&calls, two_people_head());
        let session = start(&engine).expect("start");
        assert!(matches!(
            engine.run_task("missing", task(SegmentationTask::People)),
            Err(SegmentationError::SessionNotFound(_))
        ));
        assert!(matches!(
            engine.run_task("missing", person(0)),
            Err(SegmentationError::SessionNotFound(_))
        ));
        engine.unload().expect("unload");
        assert!(matches!(
            engine.run_task(&session.session_id, task(SegmentationTask::People)),
            Err(SegmentationError::ModelNotReady(_))
        ));
        assert_eq!(calls.subject_runs.load(Ordering::SeqCst), 0);
    }

    #[test]
    fn cached_key_only_start_runs_person_from_stored_crop() {
        let (engine, calls) = loaded_engine();
        set_head(&calls, two_people_head());
        *calls.subject_alpha.lock().expect("alpha") = 0.8;
        let first = start_pattern(&engine, "photo-a").expect("start");
        engine.end_session(&first.session_id).expect("end");
        let cached = start_key_only(&engine, "photo-a").expect("cached start");
        assert!(cached.from_cache);
        let from_cache = engine
            .run_task(&cached.session_id, person(0))
            .expect("person 0 from the cached image");
        assert_eq!(calls.subject_runs.load(Ordering::SeqCst), 1);

        // A pixel start of the same image gives the same S3OD input and the same alpha.
        let pixels = start_pattern(&engine, "").expect("pixel start");
        let from_pixels = engine
            .run_task(&pixels.session_id, person(0))
            .expect("person 0 from the pixels");
        let inputs = calls.subject_center_inputs.lock().expect("inputs").clone();
        assert_eq!(inputs.len(), 2);
        assert_eq!(inputs[0], inputs[1]);
        assert_eq!(alpha_of(&from_cache), alpha_of(&from_pixels));
        assert_eq!(calls.encoder_runs.load(Ordering::SeqCst), 2);
    }

    #[test]
    fn cached_start_runs_subject_without_pixels() {
        let (engine, calls) = loaded_engine();
        *calls.subject_alpha.lock().expect("alpha") = 0.8;
        let first = start_keyed(&engine, "photo-a").expect("start");
        engine.end_session(&first.session_id).expect("end");
        let cached = start_key_only(&engine, "photo-a").expect("cached start");
        let subject = engine
            .run_task(&cached.session_id, task(SegmentationTask::Subject))
            .expect("subject");
        let mask = subject.mask.as_ref().expect("subject mask");
        // The 64 x 48 image resized to a long edge of 1024: 1024 x 768.
        assert_eq!((mask.width, mask.height), (1024, 768));
        let (values, mask_box) = alpha_of(&subject);
        assert_eq!(mask_box, MaskBox::FULL_IMAGE);
        assert!(values.iter().all(|value| *value == 0.8));
        assert_eq!(subject.subject_score, 0.95);
        assert_eq!(subject.mask_area, 1024 * 768);
        // Background 0.2 everywhere: the subject covers the whole image.
        let background = engine
            .run_task(&cached.session_id, task(SegmentationTask::Background))
            .expect("background");
        assert!(background.mask.is_none());
        assert!(
            background.message.starts_with("No background found"),
            "{}",
            background.message
        );
        assert_eq!(calls.subject_runs.load(Ordering::SeqCst), 1);
    }

    #[test]
    fn subject_not_found_when_no_alpha_reaches_half() {
        let (engine, calls) = loaded_engine();
        *calls.subject_alpha.lock().expect("alpha") = 0.49;
        let session = start(&engine).expect("start");
        for request in [SegmentationTask::Subject, SegmentationTask::Background] {
            let result = engine
                .run_task(&session.session_id, task(request))
                .expect("task");
            assert!(result.mask.is_none());
            assert!(
                result.message.starts_with("No subject found"),
                "{}",
                result.message
            );
            assert_eq!(result.subject_score, 0.95);
            assert_eq!(result.mask_area, 0);
        }
    }

    #[test]
    fn subject_failure_keeps_no_alpha() {
        let (engine, calls) = loaded_engine();
        *calls.subject_alpha.lock().expect("alpha") = 0.3;
        calls.subject_failures.store(1, Ordering::SeqCst);
        let session = start(&engine).expect("start");
        assert!(matches!(
            engine.run_task(&session.session_id, task(SegmentationTask::Subject)),
            Err(SegmentationError::Inference(message)) if message.contains("fake S3OD run failed")
        ));
        let background = engine
            .run_task(&session.session_id, task(SegmentationTask::Background))
            .expect("background after the failure");
        assert_eq!(calls.subject_runs.load(Ordering::SeqCst), 2);
        // Subject alpha 0.3 everywhere: no subject, so no background either (C9).
        assert!(background.mask.is_none());
        assert!(background.message.starts_with("No subject found"));
    }
}
