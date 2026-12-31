//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

//! Selfie Multiclass preprocessing and the five projections of its native grid.

use anyhow::{Result, bail};

use super::super::model_set::{PORTRAIT_INPUT, PORTRAIT_LOGITS, PORTRAIT_SIZE};
use super::super::tensor::TensorF32;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PortraitTask {
    Skin,
    FaceSkin,
    BodySkin,
    Hair,
    Clothes,
}

/// Samples the RGB8 pixel containing each output center, as in the pinned conversion check.
/// Both axes span the whole image. The model expects interleaved RGB in [-1, 1].
pub fn pixel_values(rgb8: &[u8], width: usize, height: usize) -> Result<TensorF32> {
    if width == 0
        || height == 0
        || width.checked_mul(height).and_then(|n| n.checked_mul(3)) != Some(rgb8.len())
    {
        bail!(
            "invalid portrait RGB8 image {width}x{height} with {} bytes",
            rgb8.len()
        );
    }
    let center = |i: usize, size: usize| (2 * i + 1) * size / (2 * PORTRAIT_SIZE);
    let mut data = Vec::with_capacity(PORTRAIT_SIZE * PORTRAIT_SIZE * 3);
    for y in 0..PORTRAIT_SIZE {
        let row = center(y, height) * width;
        for x in 0..PORTRAIT_SIZE {
            let offset = (row + center(x, width)) * 3;
            for &value in &rgb8[offset..offset + 3] {
                data.push((f32::from(value) - 127.5) / 127.5);
            }
        }
    }
    TensorF32::new(PORTRAIT_INPUT.to_vec(), data)
}

/// Six interleaved probabilities per cell, owned by one cached image.
pub struct PortraitProbabilities(Vec<f32>);

impl PortraitProbabilities {
    /// Reuses the logit allocation. A bad shape or nonfinite score discards the whole result.
    pub fn from_logits(logits: TensorF32) -> Result<Self> {
        logits.expect_shape("selfie_multiclass logits", &PORTRAIT_LOGITS)?;
        let mut data = logits.into_data();
        for cell in data.chunks_exact_mut(6) {
            if !cell.iter().all(|v| v.is_finite()) {
                bail!("nonfinite selfie_multiclass logit");
            }
            let max = cell.iter().copied().fold(f32::NEG_INFINITY, f32::max);
            let mut sum = 0.0;
            for value in cell.iter_mut() {
                *value = (*value - max).exp();
                sum += *value;
            }
            for value in cell {
                *value /= sum;
            }
        }
        Ok(Self(data))
    }

    #[cfg(test)]
    pub(crate) fn cells(&self) -> &[f32] {
        &self.0
    }

    /// Projects one task without thresholding or quantizing its fractional edges.
    pub fn alpha(&self, task: PortraitTask) -> Vec<f32> {
        self.0
            .chunks_exact(6)
            .map(|p| {
                let hair = p[1];
                let keep = (1.0 - 0.85 * hair).clamp(0.0, 1.0);
                match task {
                    PortraitTask::Skin => ((p[2] + p[3]) * keep).clamp(0.0, 1.0),
                    PortraitTask::FaceSkin => p[3] * keep,
                    PortraitTask::BodySkin => p[2] * keep,
                    PortraitTask::Hair => hair,
                    PortraitTask::Clothes => p[4],
                }
            })
            .collect()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn skin_sums_before_quantization() {
        let logits = [0.09_f32, 0.1, 0.311, 0.302, 0.107, 0.09].map(f32::ln);
        let data = logits.repeat(PORTRAIT_SIZE * PORTRAIT_SIZE);
        let result = PortraitProbabilities::from_logits(
            TensorF32::new(PORTRAIT_LOGITS.to_vec(), data).unwrap(),
        )
        .unwrap();
        for (task, expected) in [
            (PortraitTask::Skin, 0.613 * 0.915),
            (PortraitTask::BodySkin, 0.311 * 0.915),
            (PortraitTask::FaceSkin, 0.302 * 0.915),
            (PortraitTask::Hair, 0.1),
            (PortraitTask::Clothes, 0.107),
        ] {
            assert!((result.alpha(task)[0] - expected).abs() < 1e-6, "{task:?}");
        }
    }

    #[test]
    fn portrait_input_samples_both_axes_at_pixel_centers_in_rgb_order() {
        for (width, height) in [(173, 307), (307, 173), (1, 1)] {
            let rgb: Vec<_> = (0..height)
                .flat_map(|y| (0..width).flat_map(move |x| [x as u8, y as u8, 255]))
                .collect();
            let input = pixel_values(&rgb, width, height).unwrap();
            assert_eq!(input.shape(), PORTRAIT_INPUT);
            for (i, pixel) in input.data().chunks_exact(3).enumerate() {
                let sample = |pos: usize, size: usize| {
                    let source = ((pos as f64 + 0.5) * size as f64 / 256.0).floor() as usize;
                    (source as u8 as f32 - 127.5) / 127.5
                };
                assert_eq!(
                    pixel,
                    [sample(i % 256, width), sample(i / 256, height), 1.0]
                );
            }
        }
        assert!(pixel_values(&[], 0, 0).is_err());
        assert!(pixel_values(&[1, 2], 1, 1).is_err());
    }
}
