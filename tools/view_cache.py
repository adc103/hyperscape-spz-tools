"""Temporary storage for prepared views and native reference renders.

Native references depend only on the scan, camera and size, so each one is rendered
once and shared by every stage. They are kept as half-precision RGB, which is far
below the fitting error, and every caller gets its own float32 RGBA copy. The fitting
passes only read RGB, so the alpha channel comes back as zero.
"""
import atexit
from collections import deque
from concurrent.futures import ProcessPoolExecutor, ThreadPoolExecutor
import errno
import hashlib
from itertools import islice
import os
from pathlib import Path
import shutil
import tempfile
import weakref

import numpy as np

RESERVE = 1024**3  # keep this much disk free for the output and other programs


def _save(path, **arrays):
    try:
        np.savez(path, **arrays)
    except OSError as error:
        if error.errno not in (errno.ENOSPC, errno.EDQUOT):
            raise
        Path(path).unlink(missing_ok=True)
        return False
    return True


_worker = {}


def _start_worker(binary, model, directory):
    """Worker setup for parallel reference renders: one kernel thread per process."""
    os.environ["HYPERSCAPE_THREADS"] = "1"
    from fit_splats import load_raster
    _worker.update(model=model, directory=Path(directory), lib=load_raster(binary))


def _render_job(job):
    name, camera, size = job
    from fit_splats import render_reference
    target = render_reference(_worker["lib"], _worker["model"], camera, size)
    half = target[:, :, :3].astype("f2")
    path = _worker["directory"]/name
    if half.nbytes + RESERVE < shutil.disk_usage(path.parent).free and _save(path, rgb=half):
        return str(path)
    return None


class ReferenceStore:
    def __init__(self):
        self.directory = None
        self.paths = {}
        self.issued = {}

    def fingerprint(self, model):
        """Hash everything that shapes a reference render except rotation layout."""
        positions, scales, rotations, alpha, dc, sh = model
        arrays = (positions, scales, rotations, alpha, dc, sh)
        memo = self.__dict__.setdefault("fingerprints", {})
        token = tuple(id(array) for array in arrays)
        entry = memo.get(token)
        if entry and all(ref() is array for ref, array in zip(entry[0], arrays)):
            return entry[1]
        digest = hashlib.sha1()
        for array in (positions, scales, alpha, dc, sh):
            digest.update(np.ascontiguousarray(array).tobytes())
        rotation = np.asarray(rotations)
        # Quaternions and matrices describe the same scan, so hash it as matrices.
        if rotation.ndim == 2 and rotation.shape[1] == 4:
            from scipy.spatial.transform import Rotation
            rotation = Rotation.from_quat(rotation).as_matrix()
        digest.update(np.ascontiguousarray(rotation, dtype="f4").round(5).tobytes())
        value = digest.hexdigest()
        memo[token] = (tuple(weakref.ref(array) for array in arrays), value)
        return value

    def key(self, model, camera, size):
        return (self.fingerprint(model), np.asarray(camera, "f8").round(9).tobytes(), tuple(int(v) for v in size))

    def _issue(self, target, key):
        self.issued = {i: entry for i, entry in self.issued.items() if entry[0]() is not None}
        self.issued[id(target)] = (weakref.ref(target), key)
        return target

    def key_of(self, target):
        entry = self.issued.get(id(target))
        return entry[1] if entry and entry[0]() is target else None

    def load(self, key):
        with np.load(self.paths[key]) as stored:
            rgb = stored["rgb"]
        target = np.zeros((*rgb.shape[:2], 4), dtype="f4")
        target[:, :, :3] = rgb
        return self._issue(target, key)

    def _directory(self):
        if self.directory is None:
            self.directory = Path(tempfile.mkdtemp(prefix="hyperscape-references-"))
            atexit.register(shutil.rmtree, self.directory, True)
        return self.directory

    def prefetch(self, binary, model, views):
        """Render missing references for (camera, size) pairs in worker processes.

        Each reference is independent, so this spreads the Python setup and the
        native rasterization over every core. Later get() calls find them stored.
        """
        workers = int(os.environ.get("HYPERSCAPE_WORKERS", 0)) or os.cpu_count() or 1
        jobs, keys = [], set()
        for camera, size in views:
            key = self.key(model, camera, size)
            if key not in self.paths and key not in keys:
                keys.add(key)
                jobs.append((key, camera, size))
        workers = min(workers, len(jobs)//2)
        if workers < 2:
            return
        directory = self._directory()
        batch = len(self.paths)
        names = [(f"reference-{batch}-{i}.npz", camera, size) for i, (_, camera, size) in enumerate(jobs)]
        with ProcessPoolExecutor(workers, initializer=_start_worker, initargs=(binary, model, str(directory))) as pool:
            for (key, _, _), path in zip(jobs, pool.map(_render_job, names, chunksize=min(4, len(jobs)//workers))):
                if path:
                    self.paths[key] = Path(path)

    def get(self, lib, model, camera, size, render):
        key = self.key(model, camera, size)
        if key in self.paths:
            return self.load(key)
        target = render(lib, model, camera, size)
        half = target[:, :, :3].astype("f2")
        target[:, :, :3] = half
        target[:, :, 3] = 0
        if half.nbytes + RESERVE < shutil.disk_usage(self._directory()).free:
            path = self.directory / f"reference-{len(self.paths)}.npz"
            if _save(path, rgb=half):
                self.paths[key] = path
        return self._issue(target, key) if key in self.paths else target


REFERENCES = ReferenceStore()


def project_views(indices, project):
    """Prepare read-only camera projections in order with bounded memory."""
    configured = int(os.environ.get("HYPERSCAPE_WORKERS", 0)) or os.cpu_count() or 1
    workers = min(4, configured, len(indices))
    if workers < 2:
        for index in indices:
            yield index, project(index)
        return
    remaining = iter(indices)
    with ThreadPoolExecutor(max_workers=workers) as pool:
        pending = deque((i, pool.submit(project, i)) for i in islice(remaining, workers))
        for following in remaining:
            index, ready = pending.popleft()
            result = ready.result()
            pending.append((following, pool.submit(project, following)))
            yield index, result
        for index, ready in pending:
            yield index, ready.result()


class ViewCache:
    # Cache up to half the free space (at least 256 MB, at most 16 GB).
    byte_limit = None

    def __init__(self, directory, prepare):
        self.directory = Path(directory)
        self.prepare = prepare
        self.bytes_written = 0
        self.paths = {}
        self.references = {}
        if self.byte_limit is None:
            free = shutil.disk_usage(self.directory).free
            self.byte_limit = int(min(16 * 1024**3, max(256 * 1024**2, free // 2)))

    def store(self, index, view):
        view = dict(view)
        target = view.get("target")
        reference = REFERENCES.key_of(target) if isinstance(target, np.ndarray) else None
        if reference is not None:
            del view["target"]
        elif isinstance(target, np.ndarray) and target.dtype == np.float32:
            view["target"] = target.astype("f2")
        # Reserve a conservative allowance for the ZIP and array headers.
        size = sum(array.nbytes + 1024 for array in view.values())
        if size > self.byte_limit - self.bytes_written:
            return
        if size + RESERVE > shutil.disk_usage(self.directory).free:
            return
        path = self.directory / f"view-{index}.npz"
        if not _save(path, **view):
            return
        self.paths[index] = path
        self.references[index] = reference
        self.bytes_written += path.stat().st_size

    def training_views(self, order, steps, next_order=None):
        """Read ahead one view while the previous view is fitting."""
        def indices():
            current = order
            size = len(current)
            for step in range(steps):
                if step and step % size == 0 and next_order is not None:
                    current = next_order()
                yield current[step % size]

        configured = int(os.environ.get("HYPERSCAPE_WORKERS", 0)) or os.cpu_count() or 1
        sequence = iter(indices())
        if configured < 2 or steps < 2:
            for index in sequence:
                yield self.load(index)
            return
        with ThreadPoolExecutor(max_workers=1) as pool:
            pending = pool.submit(self.load, next(sequence))
            for index in sequence:
                ready = pending.result()
                pending = pool.submit(self.load, index)
                yield ready
            yield pending.result()

    def load(self, index):
        path = self.paths.get(index)
        if path is None:
            view = self.prepare(index)
            self.store(index, view)
            return view
        with np.load(path) as stored:
            view = {key: stored[key] for key in stored.files}
        if self.references[index] is not None:
            view["target"] = REFERENCES.load(self.references[index])
        elif "target" in view and view["target"].dtype == np.float16:
            view["target"] = view["target"].astype("f4")
        return view
