//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

use super::*;
use crate::service::segmentation::model_set::PORTRAIT_LOGITS;
use crate::service::segmentation::test_support::portrait_directory;
use PortraitTask::{BodySkin, Clothes, FaceSkin, Hair, Skin};

const TASKS: [PortraitTask; 5] = [Skin, FaceSkin, BodySkin, Hair, Clothes];

fn request(kind: PortraitTask) -> TaskRequest {
    task(SegmentationTask::Portrait(kind))
}

fn portrait_engine() -> (SegmentationEngine, Arc<FakeCalls>) {
    let (engine, calls) = engine_with(FakeFactory::new());
    engine.load(&portrait_directory(), "fake").unwrap();
    (engine, calls)
}

#[test]
fn five_portrait_tasks_share_one_run() {
    let (engine, calls) = portrait_engine();
    let session = start_keyed(&engine, "one").unwrap();
    let second = start_key_only(&engine, "one").unwrap();
    assert!(second.from_cache);
    assert!(resident_roles(&engine).is_empty());
    let barrier = std::sync::Barrier::new(TASKS.len());
    std::thread::scope(|scope| {
        for (i, kind) in TASKS.into_iter().enumerate() {
            let id = if i % 2 == 0 {
                &session.session_id
            } else {
                &second.session_id
            };
            let (barrier, engine) = (&barrier, &engine);
            scope.spawn(move || {
                barrier.wait();
                let result = engine.run_task(id, request(kind)).unwrap();
                let (alpha, bounds) = alpha_of(&result);
                assert_eq!(bounds, MaskBox::FULL_IMAGE);
                assert_eq!(alpha.len(), 256 * 256);
                assert_eq!(result.mask_area, if kind == Skin { 2 } else { 1 });
                assert_eq!((result.presence, result.presence_threshold), (1.0, 0.5));
                assert!(alpha[0] > 0.0 && alpha[0] < 0.5);
            });
        }
    });
    engine.end_session(&session.session_id).unwrap();
    engine.end_session(&second.session_id).unwrap();
    let reopened = start_key_only(&engine, "one").unwrap();
    let warm = engine
        .run_task(&reopened.session_id, request(Skin))
        .unwrap();
    assert_eq!(warm.model_ms, 0);
    assert_eq!(
        calls.loaded_roles(),
        [SegmentationModelRole::SelfieMulticlass]
    );
    assert_eq!(calls.portrait_runs.load(Ordering::SeqCst), 1);
    assert_eq!(calls.encoder_runs.load(Ordering::SeqCst), 0);
    assert!(calls.decoder_calls.lock().unwrap().is_empty());
    assert_eq!(calls.head_runs.load(Ordering::SeqCst), 0);
    assert_eq!(calls.subject_runs.load(Ordering::SeqCst), 0);
    assert_eq!(calls.sky_head_runs.load(Ordering::SeqCst), 0);
}

#[test]
fn failed_portrait_run_leaves_slot_empty() {
    let mut factory = FakeFactory::new();
    factory.failing_role = Some(SegmentationModelRole::SelfieMulticlass);
    factory.calls.load_failures.store(1, Ordering::SeqCst);
    let (engine, calls) = engine_with(factory);
    engine.load(&portrait_directory(), "fake").unwrap();
    let id = start(&engine).unwrap().session_id;
    let entry = entry_of(&engine, &id);
    let run = || engine.run_task(&id, request(Hair));
    assert!(matches!(run(), Err(SegmentationError::ModelNotReady(_))));
    assert!(entry.portrait.lock().unwrap().is_none());
    assert!(resident_roles(&engine).is_empty());
    calls.portrait_failures.store(1, Ordering::SeqCst);
    assert!(
        matches!(run(), Err(SegmentationError::Inference(message)) if message.contains("fake portrait run failed"))
    );
    assert!(entry.portrait.lock().unwrap().is_none());
    let mut bad = vec![0.0; PORTRAIT_LOGITS.iter().product()];
    *bad.last_mut().unwrap() = f32::NAN;
    for output in [
        TensorF32::zeros(vec![1, 6, 256, 256]),
        TensorF32::new(PORTRAIT_LOGITS.to_vec(), bad).unwrap(),
    ] {
        *calls.portrait_output.lock().unwrap() = Some(output);
        assert!(matches!(run(), Err(SegmentationError::Inference(_))));
        assert!(entry.portrait.lock().unwrap().is_none());
    }
    assert_eq!(run().unwrap().mask_area, 1);
    assert_eq!(calls.portrait_runs.load(Ordering::SeqCst), 4);
    assert_eq!(calls.loads.load(Ordering::SeqCst), 2);
}

#[test]
fn missing_portrait_role_keeps_original_tasks_available() {
    for version in [1, 2] {
        let (engine, calls) = engine_with(FakeFactory::new());
        let directory = directory_with_model_set(Some(&model_set_json(version)));
        engine.load(&directory, "fake").unwrap();
        let id = start(&engine).unwrap().session_id;
        for kind in TASKS {
            assert!(
                matches!(engine.run_task(&id,request(kind)),Err(SegmentationError::ModelNotReady(message)) if message.contains("selfie_multiclass"))
            );
        }
        assert_eq!(calls.loads.load(Ordering::SeqCst), 0);
        *calls.subject_alpha.lock().unwrap() = 0.8;
        assert!(
            engine
                .run_task(&id, task(SegmentationTask::Subject))
                .unwrap()
                .mask
                .is_some()
        );
        assert_eq!(calls.loaded_roles(), [SegmentationModelRole::Subject]);
        std::fs::remove_dir_all(directory).unwrap();
    }
}

#[test]
fn eviction_and_unload_release_portrait_probabilities() {
    let (engine, calls) = portrait_engine();
    let compute = || {
        let id = start_keyed(&engine, "portrait").unwrap().session_id;
        engine.run_task(&id, request(Clothes)).unwrap();
        let entry = entry_of(&engine, &id);
        let weak = Arc::downgrade(entry.portrait.lock().unwrap().as_ref().unwrap());
        engine.end_session(&id).unwrap();
        weak
    };
    let first = compute();
    assert!(first.upgrade().is_some());
    for i in 0..IMAGE_EMBEDDING_CACHE_CAPACITY {
        let session = start_keyed(&engine, &i.to_string()).unwrap();
        engine.end_session(&session.session_id).unwrap();
    }
    assert!(first.upgrade().is_none());
    let second = compute();
    assert_eq!(calls.portrait_runs.load(Ordering::SeqCst), 2);
    engine.unload().unwrap();
    assert!(second.upgrade().is_none());
    assert!(resident_roles(&engine).is_empty());
}

#[test]
fn half_alpha_is_present_and_smaller_values_remain_fractional() {
    let (engine, calls) = portrait_engine();
    let id = start(&engine).unwrap().session_id;
    let mut data = vec![0.0; PORTRAIT_LOGITS.iter().product()];
    data[..6].copy_from_slice(&[0.0, 0.0, -1000.0, -1000.0, -1000.0, -1000.0]);
    *calls.portrait_output.lock().unwrap() =
        Some(TensorF32::new(PORTRAIT_LOGITS.to_vec(), data).unwrap());
    let absent = engine.run_task(&id, request(Skin)).unwrap();
    assert!(absent.mask.is_none() && !absent.message.is_empty());
    assert_eq!(absent.mask_area, 0);
    let hair = engine.run_task(&id, request(Hair)).unwrap();
    assert_eq!(hair.mask_area, 1);
    assert_eq!(&alpha_of(&hair).0[..2], &[0.5, 1.0 / 6.0]);
    assert_eq!(calls.portrait_runs.load(Ordering::SeqCst), 1);
}

/// Use the local v2 archive and the two float32 Lite grids from the conversion check.
/// No weights, input photos or reference grids are distributed with the test.
#[test]
#[ignore = "requires ALTRAW_PORTRAIT_MODELS and sibling Lite probability files"]
fn portrait_provider_matches_lite_in_both_orientations() {
    let directory = PathBuf::from(std::env::var_os("ALTRAW_PORTRAIT_MODELS").unwrap());
    let engine = SegmentationEngine::new(crate::service::segmentation::platform_backend_factory());
    assert_eq!(engine.load(&directory, "").unwrap(), "alcedo-ai-mask-v2");
    assert!(resident_roles(&engine).is_empty());
    for (width, height) in [(307, 173), (173, 307)] {
        let key = format!("{width}x{height}");
        let pixels: Vec<_> = (0..height)
            .flat_map(|y| {
                (0..width).flat_map(move |x| {
                    [
                        (x + 2 * y) as u8,
                        (x / 17 * 31 + y) as u8,
                        (3 * x as i32 - y as i32) as u8,
                    ]
                })
            })
            .collect();
        let session = engine
            .start_session(StartSessionRequest {
                image: Some(RgbImageView {
                    width,
                    height,
                    rgb8: &pixels,
                }),
                image_key: &key,
            })
            .unwrap();
        let reference =
            std::fs::read(directory.parent().unwrap().join(format!("{key}.f32"))).unwrap();
        let expected: Vec<_> = reference
            .chunks_exact(4)
            .map(|bytes| f32::from_le_bytes(bytes.try_into().unwrap()))
            .collect();
        assert_eq!(expected.len(), 256 * 256 * 6);
        let entry = entry_of(&engine, &session.session_id);
        let mut previous = None;
        for kind in TASKS {
            let started = Instant::now();
            let result = engine.run_task(&session.session_id, request(kind)).unwrap();
            let duration = started.elapsed();
            let slot = entry.portrait.lock().unwrap();
            let grid = slot.as_ref().unwrap();
            if let Some(first) = &previous {
                assert!(Arc::ptr_eq(first, grid));
                assert_eq!(result.model_ms, 0);
            } else {
                let mut errors = [0.0f32; 6];
                assert_eq!(grid.cells().len(), expected.len());
                for (i, (&value, &target)) in grid.cells().iter().zip(&expected).enumerate() {
                    assert!((0.0..=1.0).contains(&value) && target.is_finite());
                    errors[i % 6] = errors[i % 6].max((value - target).abs());
                }
                println!("{key} maximum errors {errors:?}");
                assert!(errors.iter().all(|&value| value <= 1e-4));
                previous = Some(grid.clone());
            }
            let found = width == 173 && matches!(kind, Skin | BodySkin);
            assert_eq!(result.mask.is_some(), found);
            assert_eq!(result.mask_area > 0, found);
            if found {
                let (alpha, bounds) = alpha_of(&result);
                assert_eq!(bounds, MaskBox::FULL_IMAGE);
                assert_eq!(alpha.len(), 256 * 256);
                for (&value, p) in alpha.iter().zip(expected.chunks_exact(6)) {
                    let target =
                        (p[2] + if kind == Skin { p[3] } else { 0.0 }) * (1.0 - 0.85 * p[1]);
                    assert!((value - target).abs() < 1e-4);
                }
            }
            println!(
                "{key} {kind:?} elapsed={duration:?} model_ms={} area={}",
                result.model_ms, result.mask_area
            );
        }
        engine.end_session(&session.session_id).unwrap();
    }
    let status = engine.status().unwrap();
    println!("{:?}", status.models);
    assert_eq!(
        resident_roles(&engine),
        [SegmentationModelRole::SelfieMulticlass]
    );
    assert_eq!(
        status.models[0].device,
        if cfg!(windows) {
            "directml:0"
        } else {
            "coreml-native:all"
        }
    );
}
