"""LAN-only job API for the Enhance Cam local Real-ESRGAN provider."""

from __future__ import annotations

import asyncio
import hashlib
import hmac
import ipaddress
import io
import logging
import os
import shutil
import time
import uuid
import warnings
from contextlib import asynccontextmanager
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, AsyncIterator, Protocol

from fastapi import Depends, FastAPI, Header, HTTPException, Query, Request, Response
from fastapi.responses import JSONResponse, StreamingResponse
from PIL import Image, UnidentifiedImageError

VERSION = "0.1.0"
MAX_UPLOAD_BYTES = 5 * 1024 * 1024
MODEL_NAME = "realesrgan-x4plus"
DEFAULT_LAN_CIDRS = (
    "10.0.0.0/8",
    "172.16.0.0/12",
    "192.168.0.0/16",
    "127.0.0.0/8",
    "fc00::/7",
    "::1/128",
)

logging.basicConfig(
    level=os.getenv("ENHANCE_LOG_LEVEL", "INFO").upper(),
    format="%(asctime)s %(levelname)s %(message)s",
)
logger = logging.getLogger("enhance_cam")


def _positive_int(name: str, default: int) -> int:
    try:
        value = int(os.getenv(name, str(default)))
    except ValueError as exc:
        raise RuntimeError(f"{name} must be an integer") from exc
    if value < 1:
        raise RuntimeError(f"{name} must be at least 1")
    return value


def _cidrs_from_env() -> tuple[ipaddress._BaseNetwork, ...]:
    values = os.getenv("ENHANCE_ALLOWED_CIDRS", ",".join(DEFAULT_LAN_CIDRS))
    try:
        return tuple(ipaddress.ip_network(value.strip(), strict=False) for value in values.split(",") if value.strip())
    except ValueError as exc:
        raise RuntimeError("ENHANCE_ALLOWED_CIDRS contains an invalid network") from exc


@dataclass(frozen=True)
class Settings:
    token: str = os.getenv("ENHANCE_TOKEN", "")
    host: str = os.getenv("ENHANCE_HOST", "127.0.0.1")
    port: int = _positive_int("ENHANCE_PORT", 8765)
    work_dir: Path = Path(os.getenv("ENHANCE_WORK_DIR", "./data/jobs")).expanduser()
    ncnn_bin: Path = Path(os.getenv("ENHANCE_NCNN_BIN", "/usr/local/bin/realesrgan-ncnn-vulkan")).expanduser()
    model_dir: Path = Path(os.getenv("ENHANCE_MODEL_DIR", "/opt/realesrgan/models")).expanduser()
    tile_size: int = int(os.getenv("ENHANCE_TILE_SIZE", "0"))
    fallback_tile_size: int = int(os.getenv("ENHANCE_FALLBACK_TILE_SIZE", "200"))
    job_timeout_seconds: int = _positive_int("ENHANCE_JOB_TIMEOUT_SECONDS", 900)
    job_ttl_seconds: int = _positive_int("ENHANCE_JOB_TTL_SECONDS", 3600)
    allowed_cidrs: tuple[ipaddress._BaseNetwork, ...] = field(default_factory=_cidrs_from_env)


settings = Settings()


@dataclass
class Job:
    job_id: str
    image_hash: str
    provider: str
    scale: int
    work_dir: Path
    status: str = "queued"
    created_at: float = field(default_factory=time.time)
    started_at: float | None = None
    finished_at: float | None = None
    error: str | None = None
    output_path: Path | None = None
    output_bytes: int | None = None
    process: asyncio.subprocess.Process | None = None

    def as_dict(self) -> dict[str, Any]:
        now = time.time()
        elapsed = None
        if self.started_at is not None:
            elapsed = round(((self.finished_at or now) - self.started_at), 3)
        return {
            "job_id": self.job_id,
            "status": self.status,
            "provider": self.provider,
            "scale": self.scale,
            "elapsed_seconds": elapsed,
            "estimated_cost_usd": 0.0,
            "output_bytes": self.output_bytes,
            "error": self.error,
        }


class Runtime:
    def __init__(self) -> None:
        self.jobs: dict[str, Job] = {}
        self.idempotency: dict[tuple[str, str, int], str] = {}
        self.queue: asyncio.Queue[str] = asyncio.Queue()
        self.gpu_lock = asyncio.Lock()

def _client_is_allowed(request: Request) -> bool:
    if request.client is None:
        return False
    try:
        address = ipaddress.ip_address(request.client.host)
        if isinstance(address, ipaddress.IPv6Address) and address.ipv4_mapped:
            address = address.ipv4_mapped
        return any(address in network for network in settings.allowed_cidrs)
    except ValueError:
        return False


def authorize(
    request: Request,
    x_enhance_token: str = Header(..., alias="X-Enhance-Token"),
) -> None:
    if not _client_is_allowed(request):
        raise HTTPException(status_code=403, detail="client address is not on the allowed LAN")
    if not settings.token or not hmac.compare_digest(x_enhance_token, settings.token):
        raise HTTPException(status_code=401, detail="invalid enhance token")


def _validate_jpeg(data: bytes) -> tuple[int, int]:
    try:
        with warnings.catch_warnings():
            warnings.simplefilter("error", Image.DecompressionBombWarning)
            with Image.open(io.BytesIO(data)) as image:
                if image.format != "JPEG":
                    raise HTTPException(status_code=415, detail="upload must be a JPEG")
                image.verify()
                return image.size
    except HTTPException:
        raise
    except (UnidentifiedImageError, OSError, Image.DecompressionBombError, Image.DecompressionBombWarning) as exc:
        raise HTTPException(status_code=400, detail="upload is not a valid JPEG") from exc


def _is_out_of_memory(output: str) -> bool:
    lowered = output.lower()
    return any(
        marker in lowered
        for marker in (
            "out of memory",
            "vk_error_out_of_device_memory",
            "vk_error_memory_map_failed",
            "vkallocatememory failed",
            "failed to allocate memory",
        )
    )


async def _run_ncnn(job: Job) -> None:
    assert job.output_path is not None
    input_path = job.work_dir / "input.jpg"
    input_dimensions = _validate_jpeg(input_path.read_bytes())
    base_command = [
        str(settings.ncnn_bin),
        "-i", str(input_path),
        "-o", str(job.output_path),
        "-n", MODEL_NAME,
        "-m", str(settings.model_dir),
        "-s", str(job.scale),
        "-t", str(settings.tile_size),
        "-f", "jpg",
    ]

    async def run(tile_size: int) -> tuple[int, str]:
        command = list(base_command)
        command[command.index("-t") + 1] = str(tile_size)
        process = await asyncio.create_subprocess_exec(
            *command,
            stdout=asyncio.subprocess.PIPE,
            stderr=asyncio.subprocess.STDOUT,
        )
        job.process = process
        try:
            output, _ = await asyncio.wait_for(
                process.communicate(), timeout=settings.job_timeout_seconds
            )
        except asyncio.TimeoutError:
            process.kill()
            await process.communicate()
            raise RuntimeError(f"local-ncnn timed out after {settings.job_timeout_seconds}s")
        except asyncio.CancelledError:
            # Do not leave an orphaned GPU process running during server shutdown.
            process.kill()
            await process.communicate()
            raise
        finally:
            job.process = None
        return process.returncode or 0, output.decode("utf-8", errors="replace")

    return_code, output = await run(settings.tile_size)
    if return_code != 0 and settings.tile_size == 0 and _is_out_of_memory(output):
        logger.warning("job=%s automatic tiling ran out of memory; retrying tile=%d", job.job_id, settings.fallback_tile_size)
        job.output_path.unlink(missing_ok=True)
        return_code, retry_output = await run(settings.fallback_tile_size)
        output = f"{output}\n--- fixed-tile retry ---\n{retry_output}"

    if return_code != 0:
        details = output.strip()[-2000:] or f"realesrgan-ncnn-vulkan exited with code {return_code}"
        raise RuntimeError(details)
    if not job.output_path.is_file() or job.output_path.stat().st_size == 0:
        raise RuntimeError("local-ncnn reported success but produced no output JPEG")
    output_dimensions = _validate_jpeg(job.output_path.read_bytes())
    expected_dimensions = tuple(dimension * job.scale for dimension in input_dimensions)
    if output_dimensions != expected_dimensions:
        raise RuntimeError(
            f"local-ncnn produced a {output_dimensions[0]}x{output_dimensions[1]} JPEG; "
            f"expected {expected_dimensions[0]}x{expected_dimensions[1]}"
        )
    job.output_bytes = job.output_path.stat().st_size


class Provider(Protocol):
    name: str

    def available(self) -> bool: ...

    async def enhance(self, image_bytes: bytes, scale: int, options: dict[str, Any]) -> bytes: ...


class LocalNCNNProvider:
    name = "local-ncnn"

    def available(self) -> bool:
        model_files = (
            settings.model_dir / f"{MODEL_NAME}.param",
            settings.model_dir / f"{MODEL_NAME}.bin",
        )
        return (
            settings.ncnn_bin.is_file()
            and os.access(settings.ncnn_bin, os.X_OK)
            and all(path.is_file() for path in model_files)
        )

    async def enhance(self, image_bytes: bytes, scale: int, options: dict[str, Any]) -> bytes:
        job = options.get("job")
        if not isinstance(job, Job) or scale not in (2, 4):
            raise ValueError("local-ncnn requires a job context and scale 2 or 4")
        (job.work_dir / "input.jpg").write_bytes(image_bytes)
        await _run_ncnn(job)
        assert job.output_path is not None
        return job.output_path.read_bytes()


LOCAL_NCNN: Provider = LocalNCNNProvider()


async def _worker(runtime: Runtime) -> None:
    while True:
        job_id = await runtime.queue.get()
        try:
            job = runtime.jobs.get(job_id)
            if job is None or job.status != "queued":
                continue
            job.status = "running"
            job.started_at = time.time()
            try:
                async with runtime.gpu_lock:
                    result_bytes = await LOCAL_NCNN.enhance(
                        (job.work_dir / "input.jpg").read_bytes(),
                        job.scale,
                        {"job": job},
                    )
                    job.output_bytes = len(result_bytes)
                if runtime.jobs.get(job_id) is job:
                    job.status = "done"
            except Exception as exc:  # Store failures for the Vita's polling client.
                if runtime.jobs.get(job_id) is job:
                    job.status = "failed"
                    job.error = str(exc)[:2000]
                    logger.exception("job=%s provider=%s failed", job.job_id, job.provider)
            finally:
                job.finished_at = time.time()
                elapsed = round(job.finished_at - job.started_at, 3)
                logger.info(
                    "job=%s provider=%s status=%s elapsed_seconds=%.3f estimated_cost_usd=0.000000",
                    job.job_id,
                    job.provider,
                    job.status,
                    elapsed,
                )
        finally:
            runtime.queue.task_done()


async def _expire_jobs(runtime: Runtime) -> None:
    while True:
        await asyncio.sleep(60)
        cutoff = time.time() - settings.job_ttl_seconds
        for job_id, job in list(runtime.jobs.items()):
            if job.status in {"queued", "running"} or job.created_at >= cutoff:
                continue
            runtime.jobs.pop(job_id, None)
            runtime.idempotency.pop((job.image_hash, job.provider, job.scale), None)
            shutil.rmtree(job.work_dir, ignore_errors=True)


@asynccontextmanager
async def lifespan(app: FastAPI) -> AsyncIterator[None]:
    runtime = Runtime()
    app.state.runtime = runtime
    worker_task = asyncio.create_task(_worker(runtime), name="enhance-worker")
    expiry_task = asyncio.create_task(_expire_jobs(runtime), name="enhance-expiry")
    try:
        yield
    finally:
        for task in (worker_task, expiry_task):
            task.cancel()
        await asyncio.gather(worker_task, expiry_task, return_exceptions=True)


app = FastAPI(title="Enhance Cam Server", version=VERSION, lifespan=lifespan)


def _runtime(request: Request) -> Runtime:
    return request.app.state.runtime


@app.get("/v1/health", dependencies=[Depends(authorize)])
async def health(request: Request) -> dict[str, Any]:
    available = LOCAL_NCNN.available()
    return {
        "version": VERSION,
        "providers": [{"name": "local-ncnn", "available": available, "model": MODEL_NAME}],
    }


@app.post("/v1/jobs", status_code=202, dependencies=[Depends(authorize)])
async def create_job(
    request: Request,
    provider: str = Query("local-ncnn"),
    scale: int = Query(4),
) -> JSONResponse:
    runtime = _runtime(request)
    if provider != "local-ncnn":
        raise HTTPException(status_code=400, detail="only local-ncnn is enabled in M0")
    if scale not in (2, 4):
        raise HTTPException(status_code=400, detail="scale must be 2 or 4")
    if not LOCAL_NCNN.available():
        raise HTTPException(status_code=503, detail="local-ncnn binary or model files are unavailable")
    content_length = request.headers.get("content-length")
    if content_length:
        try:
            if int(content_length) > MAX_UPLOAD_BYTES:
                raise HTTPException(status_code=413, detail="JPEG must be under 5 MiB")
        except ValueError as exc:
            raise HTTPException(status_code=400, detail="invalid Content-Length") from exc

    chunks: list[bytes] = []
    total = 0
    async for chunk in request.stream():
        total += len(chunk)
        if total > MAX_UPLOAD_BYTES:
            raise HTTPException(status_code=413, detail="JPEG must be under 5 MiB")
        chunks.append(chunk)
    image_bytes = b"".join(chunks)
    if not image_bytes:
        raise HTTPException(status_code=400, detail="request body is empty")
    _validate_jpeg(image_bytes)

    digest = hashlib.sha256(image_bytes).hexdigest()
    existing_id = runtime.idempotency.get((digest, provider, scale))
    if existing_id and existing_id in runtime.jobs:
        existing = runtime.jobs[existing_id]
        return JSONResponse(
            status_code=200,
            content={"job_id": existing.job_id, "status": existing.status, "idempotent": True},
        )

    job_id = uuid.uuid4().hex
    job_dir = settings.work_dir / job_id
    job_dir.mkdir(parents=True, exist_ok=False)
    (job_dir / "input.jpg").write_bytes(image_bytes)
    job = Job(
        job_id=job_id,
        image_hash=digest,
        provider=provider,
        scale=scale,
        work_dir=job_dir,
        output_path=job_dir / "result.jpg",
    )
    runtime.jobs[job_id] = job
    runtime.idempotency[(digest, provider, scale)] = job_id
    await runtime.queue.put(job_id)
    return JSONResponse(
        status_code=202,
        content={"job_id": job_id, "status": job.status, "idempotent": False},
    )


@app.get("/v1/jobs/{job_id}", dependencies=[Depends(authorize)])
async def get_job(job_id: str, request: Request) -> dict[str, Any]:
    job = _runtime(request).jobs.get(job_id)
    if job is None:
        raise HTTPException(status_code=404, detail="job not found or expired")
    return job.as_dict()


def _parse_range(header: str, size: int) -> tuple[int, int]:
    if not header.startswith("bytes=") or "," in header:
        raise ValueError("only one byte range is supported")
    value = header[6:]
    start_text, separator, end_text = value.partition("-")
    if not separator:
        raise ValueError("invalid byte range")
    if not start_text:
        suffix = int(end_text)
        if suffix <= 0:
            raise ValueError("invalid suffix range")
        return max(0, size - suffix), size - 1
    start = int(start_text)
    end = min(int(end_text), size - 1) if end_text else size - 1
    if start < 0 or start >= size or end < start:
        raise ValueError("range is not satisfiable")
    return start, end


async def _file_chunks(path: Path, start: int, length: int) -> AsyncIterator[bytes]:
    with path.open("rb") as file:
        file.seek(start)
        remaining = length
        while remaining:
            chunk = file.read(min(64 * 1024, remaining))
            if not chunk:
                break
            remaining -= len(chunk)
            yield chunk


@app.get("/v1/jobs/{job_id}/result", dependencies=[Depends(authorize)])
async def get_result(job_id: str, request: Request) -> Response:
    job = _runtime(request).jobs.get(job_id)
    if job is None:
        raise HTTPException(status_code=404, detail="job not found or expired")
    if job.status != "done" or job.output_path is None:
        raise HTTPException(status_code=409, detail=f"job is {job.status}")
    size = job.output_path.stat().st_size
    headers = {"Accept-Ranges": "bytes", "Content-Disposition": f'inline; filename="{job_id}.jpg"'}
    range_header = request.headers.get("range")
    if range_header:
        try:
            start, end = _parse_range(range_header, size)
        except (ValueError, OverflowError):
            return Response(
                status_code=416,
                headers={**headers, "Content-Range": f"bytes */{size}"},
            )
        length = end - start + 1
        headers["Content-Range"] = f"bytes {start}-{end}/{size}"
        headers["Content-Length"] = str(length)
        return StreamingResponse(
            _file_chunks(job.output_path, start, length),
            status_code=206,
            media_type="image/jpeg",
            headers=headers,
        )
    headers["Content-Length"] = str(size)
    return StreamingResponse(
        _file_chunks(job.output_path, 0, size),
        media_type="image/jpeg",
        headers=headers,
    )


@app.delete("/v1/jobs/{job_id}", status_code=204, dependencies=[Depends(authorize)])
async def delete_job(job_id: str, request: Request) -> Response:
    runtime = _runtime(request)
    job = runtime.jobs.pop(job_id, None)
    if job is None:
        raise HTTPException(status_code=404, detail="job not found or expired")
    runtime.idempotency.pop((job.image_hash, job.provider, job.scale), None)
    if job.process is not None and job.process.returncode is None:
        job.process.terminate()
        try:
            await asyncio.wait_for(job.process.wait(), timeout=5)
        except asyncio.TimeoutError:
            job.process.kill()
            await job.process.wait()
    shutil.rmtree(job.work_dir, ignore_errors=True)
    return Response(status_code=204)


def main() -> None:
    import uvicorn

    if not settings.token:
        raise SystemExit("Set ENHANCE_TOKEN before starting the server")
    try:
        bind_address = ipaddress.ip_address(settings.host)
    except ValueError as exc:
        raise SystemExit("ENHANCE_HOST must be a specific LAN IP address") from exc
    if bind_address.is_unspecified or bind_address.is_multicast:
        raise SystemExit("ENHANCE_HOST must be a specific LAN IP, not a wildcard or multicast address")
    settings.work_dir.mkdir(parents=True, exist_ok=True)
    uvicorn.run("app:app", host=settings.host, port=settings.port, reload=False)


if __name__ == "__main__":
    main()
