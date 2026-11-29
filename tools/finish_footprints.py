"""Refine scale and opacity of the final splats against source renders."""
import tempfile

import numpy as np

from view_cache import ViewCache, project_views
from scipy.spatial.transform import Rotation

from fit_splats import cached_reference, conversion_raster, prefetch_references
from refine_splats import refine_projection, render_refined, wide_cameras


def camera_model(model):
    positions, scales, quaternions, alpha, dc, sh = model
    rotations = Rotation.from_quat(quaternions).as_matrix().astype("f4")
    return positions, scales, rotations, alpha, dc, sh


def finish_footprints(source, fitted, log_size, opacity, cameras, width):
    """Retain centers and color while correcting how the final splats blend."""
    positions, scales, quaternions, _, dc, sh = fitted
    student = camera_model((positions, scales+log_size.reshape(len(opacity), -1),
                            quaternions, opacity, dc, sh))
    teacher = camera_model(source)
    cameras = wide_cameras(cameras)
    prior = np.zeros((len(opacity), 4), dtype="f4")
    prior[:, 3] = opacity
    current = prior.copy()
    first = np.zeros_like(current)
    second = np.zeros_like(current)
    observations = np.zeros(len(opacity), dtype="i4")
    regularization = np.array([.018, .018, .018, .017], dtype="f4")
    bounds = np.array([.32, .32, .32, .29], dtype="f4")
    steps = 320
    ages = np.arange(steps+1, dtype="i4")
    first_bias_by_age, second_bias_by_age = 1-.9**ages, 1-.99**ages

    with tempfile.TemporaryDirectory(prefix="hyperscape-finish-") as scratch:
        lib = conversion_raster()
        sizes = [max(128, round(width*13/16)) if i % 2 else width for i in range(len(cameras))]
        def project_view(index):
            camera = cameras[index]
            frame_width = sizes[index]
            frame_height = round(frame_width*9/16)
            data, ids, _ = refine_projection(student, camera, frame_width, frame_height)
            radial = np.argsort(np.sum((student[0][ids]-camera[:3])**2, axis=1), kind="stable")
            return data, ids, radial

        def prepare_view(index, projection=None):
            data, ids, radial = project_view(index) if projection is None else projection
            size = sizes[index], round(sizes[index]*9/16)
            target = cached_reference(lib, teacher, cameras[index], size) if len(ids) else None
            return dict(data=data, ids=ids, target=target, radial=radial)

        cache = ViewCache(scratch, prepare_view)
        def prepare_indices(indices):
            prefetch_references(lib, teacher, [
                (cameras[i], (sizes[i], round(sizes[i]*9/16))) for i in indices
            ])
            valid = []
            for i, projection in project_views(indices, project_view):
                view = prepare_view(i, projection)
                if view["target"] is not None and np.any(view["target"][:, :, :3]):
                    cache.store(i, view)
                    valid.append(i)
            return valid

        rng = np.random.default_rng(218)
        if len(cameras) > steps:
            # A random permutation restricted to visible cameras is a uniform
            # sample of the visible set. Most captures only need one batch.
            ordered = rng.permutation(len(cameras))
            view_indices = []
            start = 0
            while start < len(ordered) and len(view_indices) < steps:
                end = start + steps - len(view_indices)
                view_indices.extend(prepare_indices(ordered[start:end]))
                start = end
            if len(view_indices) < steps:
                view_indices.sort()
                rng = np.random.default_rng(218)
                order = rng.permutation(len(view_indices))
            else:
                order = np.arange(len(view_indices))
        else:
            view_indices = prepare_indices(range(len(cameras)))
            order = rng.permutation(len(view_indices))

        if not view_indices:
            return fitted, log_size, opacity
        valid_indices = np.asarray(view_indices)

        def shuffle():
            return valid_indices[rng.permutation(len(valid_indices))]

        for step, view in enumerate(cache.training_views(valid_indices[order], steps, shuffle)):
            data, ids, target = view["data"], view["ids"], view["target"]
            frame_height, frame_width = target.shape[:2]
            params = np.zeros((len(ids), 10), dtype="f4")
            params[:, :4] = current[ids]
            _, gradient = render_refined(lib, data, params, frame_width, frame_height, target, coverage_only=True)
            radial = view["radial"]
            if np.any(radial[1:] < radial[:-1]):
                _, radial_gradient = render_refined(lib, data[radial], params[radial],
                                                   frame_width, frame_height, target, coverage_only=True)
                gradient[radial] = .65*gradient[radial]+.35*radial_gradient
            rate = .012*(1-.65*step/steps)
            lib.update_footprints(len(ids), ids, gradient, current, prior, first, second,
                                  observations, first_bias_by_age, second_bias_by_age,
                                  regularization, bounds, rate)
            if (step+1) % 64 == 0:
                print(f"Final footprint fit {step+1}/{steps}", flush=True)
    return fitted, log_size.reshape(len(opacity), -1)+current[:, :3], current[:, 3]
