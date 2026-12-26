"""Train a small convolutional regressor to restore scanned glyph strokes."""
from collections import defaultdict
from itertools import islice, zip_longest

import cv2
import numpy as np
from PIL import Image


RADIUS = 2
MAX_EXAMPLES = 96


def scanner_view(ink, rng):
    """Simulate resolution loss, thinning, faded ink, and uneven thresholding."""
    h, w = ink.shape
    h_small = max(3, round(h * rng.uniform(.28, .66)))
    w_small = max(3, round(w * h_small / h))
    thin = cv2.erode(ink, np.ones((3, 3), np.uint8))
    damage = rng.uniform(0.0, .38)
    damaged = ink * (1 - damage) + thin * damage
    damaged = cv2.GaussianBlur(damaged, (0, 0), rng.uniform(.45, 1.25))
    small = cv2.resize(damaged, (w_small, h_small), interpolation=cv2.INTER_AREA)
    small = small * rng.uniform(.66, .99) + rng.normal(0, .035, small.shape)
    if rng.random() < .55:
        y, x = rng.integers(0, h_small), rng.integers(0, w_small)
        small[y, x:x+2] *= rng.uniform(.08, .5)
    return np.clip(cv2.resize(small, (w, h), interpolation=cv2.INTER_CUBIC), 0, 1).astype(np.float32)


def neighborhoods(image):
    padded = np.pad(image, RADIUS)
    windows = np.lib.stride_tricks.sliding_window_view(padded, (2*RADIUS+1,)*2)
    return windows.reshape(image.size, -1)


def features(patches):
    # Linear stroke features and their nonlinear terms share weights at each pixel.
    return np.column_stack((patches, patches ** 2, np.ones(len(patches), np.float32)))


class StrokeRestorer:
    def __init__(self, weights, training_crops):
        self.weights = weights
        self.training_crops = training_crops

    @classmethod
    def fit(cls, examples):
        groups = defaultdict(list)
        for example in examples:
            if max(example.ink.shape) >= 14:
                groups[example.role, example.label].append(example.ink)
        samples = [ink for group in zip_longest(*groups.values()) for ink in group if ink is not None]
        if len(samples) < 4:
            return None
        rng = np.random.default_rng(5267)
        columns = 2 * (2*RADIUS+1)**2 + 1
        gram = np.zeros((columns, columns), np.float64)
        target = np.zeros(columns, np.float64)
        for ink in islice(samples, MAX_EXAMPLES):
            scale = 32 / max(ink.shape)
            size = tuple(max(4, round(value * scale)) for value in ink.shape[::-1])
            clean = cv2.resize(ink.astype(np.float32)/255, size, interpolation=cv2.INTER_AREA)
            clean = np.pad(clean, 3)
            pixels = clean.ravel()
            for _ in range(6):
                noisy = scanner_view(clean, rng)
                # Emphasize actual strokes over the surrounding white pixels.
                weight = np.sqrt(.3 + .7*np.maximum(noisy.ravel(), pixels))
                design = features(neighborhoods(noisy)) * weight[:, None]
                gram += design.T @ design
                target += design.T @ ((pixels - noisy.ravel()) * weight)
        penalty = .002 * np.trace(gram) / columns
        weights = np.linalg.solve(gram + np.eye(columns)*penalty, target)
        return cls(weights.astype(np.float32), min(len(samples), MAX_EXAMPLES))

    def predict(self, ink):
        # Use the same glyph scale at fit and inference for the learned convolution.
        height, width = ink.shape
        scale = 32 / max(ink.shape)
        size = max(4, round(width*scale)), max(4, round(height*scale))
        source = np.pad(cv2.resize(ink, size, interpolation=cv2.INTER_LINEAR), 3)
        corrected = source.ravel() + features(neighborhoods(source)) @ self.weights
        corrected = corrected.reshape(source.shape)[3:-3, 3:-3]
        # Keep restoration close to observed ink; the model can bridge a small gap.
        neighborhood = cv2.dilate(source[3:-3, 3:-3], np.ones((5, 5), np.uint8))
        corrected = np.minimum(np.clip(corrected, 0, 1), neighborhood)
        return cv2.resize(corrected, (width, height), interpolation=cv2.INTER_LINEAR)

    def paint(self, image, enlarged, region, scale):
        """Restore the observed grayscale symbol inside the scan's existing box."""
        bounds = tuple(value*scale for value in region.box)
        gray = np.asarray(image.convert("L").crop(region.box), dtype=np.float32)
        background = np.percentile(gray, 90)
        foreground = np.percentile(gray[region.ink > 0], 15)
        if background - foreground < 48:
            return False
        ink = np.clip((background-gray)/(background-foreground), 0, 1)
        upscaled = cv2.resize(ink, tuple(n*scale for n in ink.shape[::-1]), interpolation=cv2.INTER_CUBIC)
        upscaled = np.clip(upscaled, 0, 1)
        restored = .82*self.predict(upscaled) + .18*upscaled
        patch = np.uint8(np.clip(background-restored*(background-foreground), 0, 255))
        enlarged.paste(Image.fromarray(patch).convert("RGB"), bounds[:2])
        return True
