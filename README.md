# Lumen Cam (PS Vita app)

A Vita camera app in the style of the stock one, with automatic photo enhancement. Source is in `vita/`; the optional PC server below is for people who want to run their own upscaler.

**Get the VPK:** push to GitHub and download `LumenCam-VPK` from the Actions run (`.github/workflows/vita.yml`), or build locally with VitaSDK (`vdpm install libvita2d libjpeg-turbo curl jansson libwebp libpng freetype`, then `cmake -S vita -B build && cmake --build build`). Install with VitaShell.

**Using it:** photos go to `ux0:picture/LUMEN/` as `IMG_<time>.jpg` (the untouched original). Enhanced copies sit beside it as `_LX.jpg` (on-device "Lumen engine": noise reduction, white balance, shadow lift, highlight roll-off, sharpening, 2x Lanczos) and `_AI.jpg` (cloud Real-ESRGAN, 2x or 4x). The in-app Gallery shows all of them; open a photo to get the Before/After slider (L/R cycles versions, Triangle flips, Square toggles pixel view).

**Modes (Triangle):** Photo, Night (stacks 6 aligned frames), HDR (fuses 3 exposures), Panorama (sweep right). Also timer, EV, effects, grid, front/rear.

**Free AI, no setup:** by default it calls a public Real-ESRGAN Hugging Face Space with no key or account. Those Spaces are community-run and may be asleep, slow (CPU) or removed. When the AI step fails, you keep the Lumen-engine version, and the job is retried when Wi-Fi returns. More Spaces can be added in `ux0:data/LumenCam/providers.txt` as `name|https://host.hf.space|endpoint_x2|endpoint_x4`. You can also point the app at the server below (Settings > PC server).

**Not verified on hardware:** camera frame format/colour order (Settings > "Fix red/blue colours" is the escape hatch), the free Space's exact endpoint behaviour, and panorama quality. `ux0:data/LumenCam/log.txt` records errors; enable Settings > Debug overlay to see them live. The AI step is generative-free (Real-ESRGAN) but it only upscales and denoises; it cannot recover detail the sensor never captured.

---


# Enhance Cam — M0 server

M0 is the LAN-only Python server and local Real-ESRGAN ncnn/Vulkan provider. Cloud providers, Vita software, camera capture, and the compare screen are intentionally not part of this milestone. The server never needs CUDA, a cloud account, or provider API keys.

## 1. Install the Vulkan upscaler

Use the official [Real-ESRGAN ncnn Vulkan release](https://github.com/xinntao/Real-ESRGAN-ncnn-vulkan/releases/latest). The current official Linux release bundle includes the `realesrgan-ncnn-vulkan` executable and its model directory. Extract it on both hosts and configure paths to the same x86-64 executable and model files. The selected model is `realesrgan-x4plus`.

On the desktop, confirm Vulkan sees the GTX 750 Ti before testing:

```sh
vulkaninfo --summary
/opt/realesrgan/realesrgan-ncnn-vulkan -h
```

Install the NVIDIA Vulkan driver/runtime and `vulkan-tools` as needed. This server invokes the Vulkan binary directly; it does not install or use CUDA or PyTorch. Verify the Steam Deck's Vulkan runtime separately. The Deck timing and compatibility have not been measured here.

## 2. Install and configure the server

Python 3.10+ is recommended. From the repository root:

```sh
python3 -m venv .venv
.venv/bin/pip install -r server/requirements.txt
cp server/server.env.example server/server.env
```

Edit `server/server.env` for the host's reserved LAN IP and the correct LAN CIDR. Set a strong shared token (`openssl rand -hex 32`), binary/model paths, and a writable jobs directory. Do not bind to `0.0.0.0`; `ENHANCE_HOST` must be a specific interface IP. Keep this env file private and out of version control.

For a foreground desktop test, load the settings and run the server from the repository root:

```sh
set -a
. ./server/server.env
set +a
export ENHANCE_WORK_DIR="$PWD/server/data/jobs"
# For a same-machine smoke test, use loopback:
export ENHANCE_HOST=127.0.0.1
export ENHANCE_ALLOWED_CIDRS=127.0.0.0/8
python3 server/app.py
```

In another terminal, set `ENHANCE_TOKEN` to the same secret and use `SERVER_URL=http://127.0.0.1:8765`. For a LAN test, instead bind to the reserved LAN IP and set `ENHANCE_ALLOWED_CIDRS` to the router's LAN subnet. The script's default address is `http://192.168.1.25:8765`; override it for your host's address.

## 3. M0 test with curl

From the repository root, generate the deterministic 640x480 JPEG, then submit and poll it through the server API:

```sh
python3 scripts/make_sample.py
export ENHANCE_TOKEN='the-secret-from-server.env'
SERVER_URL=http://127.0.0.1:8765 bash scripts/test_local.sh sample-640x480.jpg enhanced-sample.jpg
```

The script prints the health response, job ID, and final 4x job status (including `elapsed_seconds`; processing time, not pure model inference). It fully decodes the downloaded JPEG, checks its dimensions are exactly 4x the input, checks byte-range support (expected HTTP 206), and verifies that identical uploads reuse a job but different scales do not. Only the 4x sample waits for inference, so cache checks do not double the test time. The extra 2x request is safe to delete or leave to expire. Results and job records expire after one hour by default.

Static and cancellation checks are also available, though they do not prove Vulkan inference works:

```sh
.venv/bin/python scripts/check_server.py
```

A manual request sequence, if preferred:

```sh
curl -H "X-Enhance-Token: $ENHANCE_TOKEN" http://192.168.1.25:8765/v1/health
curl -i -H "X-Enhance-Token: $ENHANCE_TOKEN" -H 'Content-Type: image/jpeg' \
  --data-binary @sample-640x480.jpg \
  'http://192.168.1.25:8765/v1/jobs?provider=local-ncnn&scale=4'
# Poll /v1/jobs/JOB_ID until status is done, then:
curl -H "X-Enhance-Token: $ENHANCE_TOKEN" \
  http://192.168.1.25:8765/v1/jobs/JOB_ID/result -o enhanced-sample.jpg
```

The same test should then be run on the Deck, using its reserved IP and the same release executable/model files. Compare the `elapsed_seconds` values; the service logs also report job ID, provider, timing, and zero local-provider cost.

## 4. systemd deployment (optional for M0)

The included unit runs as a restricted `enhance` user and uses `systemd-inhibit` to block host sleep while the service is active. Install the repository under `/opt/enhance-cam`, create the service account and writable job directory, install the virtual environment there, and keep the binary/model readable by the service account:

```sh
sudo useradd --system --home-dir /var/lib/enhance-cam --create-home --shell /usr/sbin/nologin enhance
sudo install -d -o enhance -g enhance /var/lib/enhance-cam/jobs
sudo install -d -m 0700 /etc/enhance-cam
sudo install -m 0600 server/server.env /etc/enhance-cam/server.env
sudo install -m 0644 server/systemd/enhance-server.service /etc/systemd/system/enhance-server.service
sudo systemctl daemon-reload
sudo systemctl enable --now enhance-server
```

Update `/etc/enhance-cam/server.env` to use `/opt/enhance-cam/.venv`, the LAN address, and actual binary/model paths before starting. Ensure the service user can access the host's Vulkan device nodes (often the `render` group, depending on driver). Limit the firewall rule for port 8765 to the trusted Wi-Fi LAN. Do not forward this port from the router or expose it to the internet.

## What to return for the M0 checkpoint

Run the sample test once on the desktop and once on the Steam Deck, then paste back:

1. Each host's GPU/device name and `vulkaninfo --summary` device/driver lines.
2. Each `/v1/health` response.
3. Each final job-status JSON, especially `elapsed_seconds`, plus whether `enhanced-sample.jpg` opens and its file size.
4. Any failed test's full `curl`/script error and the related service log (`journalctl -u enhance-server -n 80 --no-pager` if using systemd).

The hosts are not accessible from this chat, so no desktop or Deck inference timing is claimed yet. M0 is complete after both tests pass and the real timings are reported; then stop before starting M1.
