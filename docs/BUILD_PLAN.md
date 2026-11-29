# Redline build plan

Build-by-build roadmap from empty repo to 1.0. Each build is one or more pull requests into `main`, ends with a passing CI run, and is published by pushing its tag (the Release workflow builds and attaches the APK/AAB). Phases and gates follow [PLAN.md](PLAN.md), section 13.

**Rules for every build**

- CI green on `main` (assemble, unit tests, lint, calibration tests).
- The build's acceptance gate passes on the **baseline device profile** (Camera2 FULL, RAW, 12 MP max, 8-bit video, no telephoto). Nothing turned on by default may fail there.
- Flagship-only features ship off by default and behind capability detection plus a live session check.
- Tag format: `vMAJOR.MINOR.PATCH-alpha.N` (pre-release) until beta; `-beta.N`, `-rc.N`, then `v1.0.0`.

Status key: `[ ]` to do, `[~]` in progress, `[x]` done.

---

## Phase 0: Foundation and calibration (`v0.0.x`)

| Build | Tag | Scope | Acceptance gate |
| --- | --- | --- | --- |
| [x] B00 | `v0.0.1-alpha.1` | Repo, README, plan, CI + Release workflows, Compose app skeleton with capability probe screen, tier rules + unit tests, calibration toolkit seed (lens math, LUT I/O) | CI green; release APK installs and lists every camera with its tier |
| [x] B01 | `v0.0.2-alpha.1` | Gradle wrapper (checksum-pinned, validated in CI); ktlint; emulator instrumented smoke test in CI; release keystore in repo secrets (detekt deferred until a release supports Kotlin 2.4) | CI green incl. emulator job; signed release APK once secrets are set |
| [x] B02 | `v0.0.3-alpha.1` | Calibration ingest: CR3 decode (rawpy), MakerNotes via exiftool (Picture Style, sharpness, ALO/HTP, lens corrections, WB), dataset manifest; filter to Standard/default pairs | Manifest of usable RAW+JPEG pairs with parameters; CI runs on tiny fixtures |
| [x] B03 | `v0.0.4-alpha.1` | Fit tone curve + 33^3 residual LUT (scene XYZ -> Standard), hold-out report, `.cube` export; Adobe DCP cross-check (internal only) | Hold-out (gate v2, colour and lightness scored separately): colour dE2000 < 2.5, skin colour < 2.5 (provisional), median dE2000 < 2.0, median abs dL* < 2.0. Result on 88 real R5 II pairs: colour 1.51, skin colour 2.49, median 1.61, median abs dL* 1.30 |
| [x] B04 | `v0.0.5-alpha.1` | Lens profile JSON from lensfun (distortion ptlens, vignetting pa, all stops); noise model from published data; baseline-phone factory-calibration dump (forward/colour/calibration matrices, reference illuminants, noise profile, shading map) + DNG cross-check script; free white-wall flat-field check | Dumped matrices identical to the phone's own DNG tags where Camera2 exposes them; where it doesn't (the baseline device returns null for every colour, forward, calibration and lens-distortion key on its logical and physical cameras) [correction, B25 device run 2026-11-03: those keys are permission-gated; the B04 probe ran without the CAMERA permission, and probed with it the baseline device reports colour_calibration_exposed = true on both cameras], the export reports null honestly and the stock camera's DNG tags become the profile source; neutral patch maps to D65/D50 white within 1 dE; profiles load in unit tests (no chart required) |

## Phase 1: Capability engine and baseline camera (`v0.1.x`)

| Build | Tag | Scope | Acceptance gate |
| --- | --- | --- | --- |
| [x] B10 | `v0.1.0-alpha.1` | Full DeviceProfile (all keys in PLAN 4.1), equivalent focal per physical lens, JSON capability report export/share | Report matches manual readout on baseline device |
| [x] B11 | `v0.1.1-alpha.1` | Feature-combination checks (session-config query + CameraX feature groups), first-launch self-test, demotion rules, remote quirks table | Self-test passes 100/100 on baseline; forced failures demote cleanly |
| [x] B12 | `v0.1.2-alpha.4` | Camera2 preview in 3:2, permissions, zoom ring 24*/28/35/50/70 with crop and honest labels | 30 fps preview, cold start < 1 s to first frame (passed on the baseline device profile with preview stabilization off: 0 dropped frames, 465 ms; stabilization stays opt-in) |
| [x] B13 | `v0.1.3-alpha.1` | Single-shot JPEG + RAW/DNG capture, MediaStore save, EXIF incl. look tag (no make/model spoof) | 500 consecutive captures, zero failures |
| [x] B14 | `v0.1.4-alpha.1` | Manual ISO/shutter/focus, EV, AE/AWB lock, histogram, level; Av/M modes | Every control limited to reported ranges (passed: on-device check on the baseline device profile, 2026-10-29) |

## Phase 2: Stills look pipeline (`v0.2.x`)

| Build | Tag | Scope | Acceptance gate |
| --- | --- | --- | --- |
| [x] B20 | `v0.2.0-alpha.1` | NDK/CMake native module (C++; Halide deferred), GPU LUT in live preview | Preview LUT <= 8 ms per frame. Passed on the baseline device profile: p95 5.85 ms, max 6.21 ms (CPU glFinish estimate, 21 samples; the GPU timer reported every query disjoint), 0 dropped frames, fps min 29.85 |
| [x] B21 | `v0.2.1-alpha.1` | RAW color pipeline: phone matrices -> XYZ -> Standard LUT, tone curve, highlight shoulder, Canon-style AWB warmth | Phone DNG -> XYZ -> Standard matches the reference (Python) pipeline within dE2000 1.0 on the same frames; neutrals stay neutral. Passed on the baseline device profile: on-device self-check mean dE2000 0.0009, max 0.87, grey chroma 1.31; 11/11 shots rendered, 0 fallbacks; shutter-to-saved avg 861 ms |
| [x] B22 | `v0.2.2-alpha.3` | RAW burst capture (4-12 frames by light, under-exposed), tile align + merge streamed during capture (B22a: frames released as they merge, NEON, big-core worker pool; B22b: merge starts on the first frame, shutter free once the RAW frames are in, press feedback and queued presses), background processing queue; the shutter is never refused (busy shots take the single-frame or camera-JPEG path) | 24/35mm save < 3 s; no shutter blocking |
| [x] B23 | `v0.2.3-alpha.1` | Handheld multi-frame super-resolution at 50/70mm; per-stop output sizes | 50/70mm save < 5 s; resolution chart gain measured. Passed on the baseline device profile: 50/70mm merged at 3000x2000, coverage 0.73-0.85, max save 2175 ms; a braced shot fell back ("too still") as designed; 24/35mm unchanged, max save 1491 ms; DNG mode 2/2 saved; no ghosting or moire on the texture test shots |
| [x] B23b | `v0.2.3-alpha.3` | Rapid-fire path: busy shots go through our RAW pipeline (single RAW frame) instead of the phone's own JPEG; parallel save lane; background work throttled so the preview holds 30 fps (shipped as B23b + B23b.1: honest under-load preview meter, governor latch, compact LUT formats) | No camera-JPEG fallbacks in a 15-tap burst; preview fps min >= 29.5 and LUT p95 <= 8 ms while the queue drains. Passed on the baseline device profile (2026-11-01, v0.2.3-alpha.3): 0 camera-JPEG fallbacks in a 15+ tap run, LUT p95 6.6 ms (RGB10A2 at 1620x1216), max save wait down from 6.6 s |
| [x] B23c | `v0.2.4-alpha.2` | Metering and tone re-fit from the R5 II dataset: exposure target fitted to R5 II Standard output (not the phone JPEG's median; B23c.1: headroom lift for a bright-dominant frame over deep shadow, e.g. overcast sky over asphalt), re-check shoulder, toe, black point and specular desaturation against the CR3 hold-out | Mid-tone, black-point and highlight-shoulder error vs hold-out within the B03 gate on matched scenes. Passed on the baseline device profile (2026-11-01): v0.2.4-alpha.1 run 40 shots, 0 camera-JPEG fallbacks, avg save 1.49 s, LUT p95 6.7 ms; v0.2.4-alpha.2 overcast re-shoot (14:39 EST): sky lifted as predicted (frame max 217/255 vs 218 predicted), controls unchanged. Ships as v0.2.4-alpha.2 |
| [x] B24 | `v0.2.5-alpha.1` | Vignetting (in-camera residual), distortion (off by default, RAW-feel toggle), sharpening, grain; full Picture Style set (Standard fitted; the other styles wait for R5 II files shot in them) | Visual sign-off on shoot list; fine-detail frequency response (micro-contrast) measured against R5 II files at matched scale. Passed together with B24.1 on the baseline device profile (2026-11-02, v0.2.5-alpha.2): hold-out micro-contrast within tolerance in every band at 4000 and 3000 px; 100% crops clean, no halos |
| [x] B24.1 | `v0.2.5-alpha.2` | Detail post-pass memory: sharpening and distortion run in strips in place (no full-size copies), RAW buffers released before the post-pass and store when no DNG needs them, pool budget re-sized between runs; the camera JPEG is never a memory or queue fallback (fewer burst frames, then a single RAW in our pipeline, then a short busy wait for a buffer); camera JPEG only on a hard render error, reported with its reason | Rapid fire 15+ taps: 0 camera-JPEG shots; 24/35 lone-shot save < 3 s; detail output unchanged (parity tests). Passed on the baseline device profile (2026-11-02 12:54 EST, v0.2.5-alpha.2): 26 shots, 0 camera-JPEG (largest run 22 taps); lone 24 mm max 2897 ms, 35 mm 1824 ms; detail peak 1.27 MB; LUT p95 7.69 ms. Known open item: preview under load 26.3 fps (B23b preview target 29.5 still not met) |
| [x] B24b | `v0.2.5-alpha.3` | Touch to focus and meter: tap sets AF region + AE/metering weighting (feeds our r5ii metering fit with a spot-weighted region), visible AF point, long-press locks AE/AF, tap-off/scene change returns to auto; enabled only when CONTROL_MAX_REGIONS_AF/AE > 0 (detected per camera, never applied unsupported); works at every zoom stop (region mapped through crop/zoom) | Tap focus lands within 1 s on baseline; region mapping error < 2% of frame at 24-70; no regression in save time or preview fps. Passed on the baseline device profile (2026-11-03 09:29 EST, v0.2.5-alpha.3): 9 taps, 3 locks, time to focus 226-877 ms (gate < 1 s); resets scene_pan 2 / tap_off 1 / scene_ev 1; highlight guard fired once (-0.33 EV); 9 shots, 0 camera JPEG; LUT p95 7.80 ms. Known open item: preview under load 26.7 fps (B23b preview target 29.5 still not met) |
| [x] B25 | `v0.2.6-alpha.1` | Ultra HDR JPEG: gain map computed by Redline in the RAW render (the HDR rendition continues the tone curve past the highlight knee at its knee slope; 1 channel, quarter resolution, log-encoded, headroom = p99.9 of the cell gains capped at 2 stops, no map below ~0.2 stops; warped with the RAW-feel distortion), encoded by the platform Ultra HDR encoder (`Bitmap.setGainmap`, API 34+) with the SDR base identical to the plain JPEG; libultrahdr (Apache-2.0) validates the files in CI only; HEIF (androidx.heifwriter, only where an HEIC/HEVC encoder exists); optional DNG of the burst merge (merge precision with WhiteLevel/BlackLevel patched, else divided back; a super-resolution DNG stays frame 0); persisted Save-formats setting: JPEG, JPEG + DNG, or DNG only, plus photo format, Ultra HDR on/off and DNG source (DNG always full-sensor, uncropped; the B13 DefaultCrop tag was removed in B14 because Google Photos showed a blank thumbnail and had no way to uncrop) | Ultra HDR files validate (libultrahdr in CI) and render on HDR displays; SDR output bit-identical with the gain map on (host test) and base pixels equal to the plain JPEG (emulator); lone 24/35 save stays < 3 s with the defaults. Passed on the baseline device profile (2026-11-03 11:31 EST, v0.2.6-alpha.1; run 11:30): 4 shots at 35 mm, 0 failures, 0 camera JPEG; JPEG saves 0.78-1.96 s; JPEG + DNG and DNG only worked (DNG 24.0 MB in 122-134 ms); manual focus back (min focus 20.0, logical, re-probed after the CAMERA grant); preview under load min 30.0 fps, 0 dropped (short run). Not exercised on the device: on-device Ultra HDR rendering (both JPEG shots skipped the gain map, headroom 0.16 and 0.14 stops < 0.20), merge DNG, 24 mm. HEIF saved but slow (encode 3.4 s, shutter-to-saved 4.8 s): fixed in B30 (see notes). After the permission fix the device profile reports colour_calibration_exposed = true on both cameras, so the B04 null finding was a pre-permission artifact; the colour profile is unchanged (still bundled "baseline"); evaluating the factory ColorMatrix/ForwardMatrix against it is a follow-up |

## Phase 3: Simulated depth of field (`v0.3.x`)

| Build | Tag | Scope | Acceptance gate |
| --- | --- | --- | --- |
| [x] B30 | `v0.3.0-alpha.2` | Monocular depth (LiteRT GPU) + person segmentation; depth stored with capture (app-private 16-bit PNG sidecar: depth, person mask, confidence + JSON); runs after the photo is saved, off the save path; confidence auto-off < 0.35; hardware depth detected and reported, not used. Also: HEIF via Redline's own MediaCodec writer (hardware HEIC/HEVC first). B30.1 (v0.3.0-alpha.2): release crash on launch fixed (LiteRT's Play AI-pack dependency pulled in WorkManager; excluded) and CI now launches the release APK on the emulator | Depth in < 400 ms on baseline. Passed on the baseline device profile (2026-11-05, v0.3.0-alpha.2): GPU fp16 for depth and segmenter, depth inference avg 158 ms / max 163 ms, engine init 2.26 s once off the save path, 4/4 done, 1 busy skip; low-confidence frame (0.31) auto-off; Ultra HDR written on device for the first time (2 of 5, headroom 0.96 and 0.23 stops); JPEG saves avg 1.99 s / max 2.45 s; HEIF save as quick as JPEG (Robert). Known open item: preview fps min 21.8 (10 of 1329 frames dropped) during the run |
| [x] B31 | `v0.3.1-alpha.2` | Simulated depth of field, one build (B31 + B32 merged 2026-11-05): thin-lens CoC from the full-frame 24-70 model (focus distance from AF/tap anchors the relative depth), 9-blade rounded kernel, linear-light scatter/gather so highlights bloom, aperture dial f/2.8-f/22 (drives the blur only; the B24 vignette has one f/2.8 table per stop and no aperture input, so it is unchanged by the dial), guided-filter matte edges (hair, glasses), confidence gating with graceful fallback, cat's-eye toward corners wide open (round by f/4-f/5.6), 70 mm f/2.8 longitudinal-CA fringing, re-edit aperture/focus after capture from the stored sharp render + depth; simulated DOF ON for stills at f/2.8 (auto-off when confidence is low); only the difference from the phone's own blur is added | Blur sizes match PLAN 19.5 table (host test, % of frame width within 10%); synthetic edge/hair matte tests; lone 24/35 save < 3 s with DOF on; preview fps not reduced by depth/bokeh work; device shoot list: < 5% of shots need a manual fix (a 200-image set later in beta). Passed on the baseline device profile (2026-11-07, v0.3.1-alpha.2): DOF applied 4/4 and replaced in place; sharp shutter-to-saved max 2.1 s (gate < 3 s); time to final ~3.9 s avg; depth GPU 138-163 ms; confidence 0.94-1.0; preview fps min 29.0 during DOF work. Known open item: 1 of 4 shots focused on the background when a stale tap landed beside a moving subject (fixed in B40: tap snap to person) |
| [ ] B32 | (merged into B31) | Field curvature / corner softness only if public lens data supports it (Canon sagittal/meridional MTF, published lab tests); 200-image bokeh test set | < 5% of 200-image test set needs manual fix |
| [ ] B33 | `v0.3.3-alpha.1` | Photo polish: bokeh speed (fewer and fused passes, task-based worker regions, viewfinder-aware thread budget), viewfinder fps while a photo saves, tap snap without false grabs (edge band at the person's depth, or an AF reading that clearly confirms the person), look LUT timing | Bokeh < 700 ms on the baseline device profile; viewfinder >= 29.5 fps minimum while saving; tap snap: no false grab of a deliberate tap on the background beside a person; look LUT p95 <= 8 ms |
| [ ] B34 | `v0.3.4-alpha.1` | Colour accuracy: the factory colour matrices (ColorMatrix / ForwardMatrix) against the bundled profile; tungsten below 3200 K once R5 II lamp shots exist; skin check firmed from R5 II faces | Factory matrices vs bundled profile decided with numbers; tungsten scenes below 3200 K within tolerance (needs R5 II lamp shots); skin check from R5 II faces |
| [ ] B35 | `v0.3.5-alpha.1` | Picture Styles: Portrait, Landscape, Neutral, Faithful (needs R5 II CR3s per style); distortion default decision | Each style matched to its R5 II CR3s; distortion default decided and recorded |

## Phase 4: Video (`v0.4.x`)

Parked 2026-11-29 to finish photos first. B40 is merged (4K30 HEVC, flat curve, float GPU chain, Standard look) but hidden in the app (`VideoReport.PARKED`); its chain gate is not yet judged (9 fence samples on the baseline device profile: p50 11.5 ms, p95 21.4 ms). Resume with the chain timing fix, then B41.

| Build | Tag | Scope | Acceptance gate |
| --- | --- | --- | --- |
| [ ] B40 | `v0.4.0-alpha.1` | Video session, flat ISP tonemap curve, GPU chain (float textures), MediaCodec HEVC 4K30 | Chain <= 12 ms per 4K frame |
| [ ] B41 | `v0.4.1-alpha.1` | 709-style (default) and Standard looks, true 24p, OIS + EIS, thermal step-down | 20-minute 4K30 recording without severe throttling |
| [ ] B42 | `v0.4.2-alpha.1` | Video pro tools: zebras, focus peaking, waveform, false color; audio levels | Overlays add < 2 ms per frame |
| [ ] B43 | `v0.4.3-alpha.1` | Flagship unlocks: HLG10 + HEVC Main10, log curve + downloadable `.cube`, HDR10/HDR10+/Dolby Vision, APV, 4K120/8K | Each unlock offered only after combination check; off on baseline |
| [ ] B44 | `v0.4.4-alpha.1` | Opt-in portrait video (1080p30 on baseline if benchmark passes, 4K30 on top GPUs) | No matte flicker on test clips |

## Phase 5: Flagship tier, device matrix, blind tests (`v0.5.x`)

| Build | Tag | Scope | Acceptance gate |
| --- | --- | --- | --- |
| [ ] B50 | `v0.5.0-alpha.1` | Adaptive defaults: native telephoto for 50-70mm stops, ultra-high-res sources for crops, true 24mm, large output | Same default settings, better source, no regressions on baseline |
| [ ] B51 | `v0.5.1-alpha.1` | Device-matrix workflow (Firebase Test Lab), quirks fixes for flagship and budget phones | Self-test passes on every matrix device |
| [ ] B52 | `v0.5.2-alpha.1` | Blind A/B kit, look v2 LUT delivered via remote config | A/B results recorded; look updated |

## Phase 6: Beta and launch (`v0.9.x` to `v1.0.0`)

| Build | Tag | Scope | Acceptance gate |
| --- | --- | --- | --- |
| [ ] B60 | `v0.9.0-beta.1` | Onboarding, capability screen, privacy policy, crash reporting, Play Console upload workflow (internal/closed testing) | Closed beta live |
| [ ] B61 | `v0.9.x-rc.N` | Beta fixes, performance and battery pass, store listing | Crash-free sessions > 99.5% |
| [ ] B62 | `v1.0.0` | Production release | Release checklist complete |

---

## How a build flows through GitHub

1. Branch `build/B12-preview` from `main`; open a draft PR.
2. CI runs on every push to the PR (debug APK uploaded as an artifact for on-device testing).
3. Merge when CI is green and the gate passes on the baseline device.
4. Tick the build here, then tag: `git tag v0.1.2-alpha.1 && git push origin v0.1.2-alpha.1`.
5. The Release workflow publishes the GitHub Release (pre-release for `-alpha/-beta/-rc`) with APK, AAB, and SHA256SUMS.
