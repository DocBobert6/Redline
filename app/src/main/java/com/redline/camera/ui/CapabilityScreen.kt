package com.redline.camera.ui

import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawingPadding
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.material3.Card
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.unit.dp
import com.redline.camera.BuildConfig
import com.redline.camera.capability.CameraFacts
import com.redline.camera.capability.CameraProfile
import com.redline.camera.capability.CapabilityState
import com.redline.camera.capability.CheckStatus
import com.redline.camera.capability.ComboStatus
import com.redline.camera.capability.DeviceProfile
import com.redline.camera.capability.FactoryCalibration
import com.redline.camera.capability.FeaturePolicy
import com.redline.camera.capability.TierRules
import com.redline.camera.capture.BurstReport
import com.redline.camera.capture.CaptureStats
import com.redline.camera.capture.DngSource
import com.redline.camera.capture.PhotoFormat
import com.redline.camera.capture.SaveFormatsReport
import com.redline.camera.capture.SaveFormatsUi
import com.redline.camera.capture.SuperResReport
import com.redline.camera.colour.ColourPipelineReport
import com.redline.camera.depth.DepthReport
import com.redline.camera.dof.DofReport
import com.redline.camera.look.LookPreviewReport
import com.redline.camera.manual.ManualCaps
import com.redline.camera.manual.ManualMath
import com.redline.camera.video.VideoReport

@Composable
fun CapabilityScreen(
    cameras: List<CameraFacts>,
    calibrations: Map<String, FactoryCalibration> = emptyMap(),
    onShareCalibration: (FactoryCalibration) -> Unit = {},
    profile: DeviceProfile? = null,
    onShareReport: () -> Unit = {},
    onShareReportFile: (() -> Unit)? = null,
    state: CapabilityState = CapabilityState(),
    onRunSelfTest: () -> Unit = {},
    onRepeatSelfTest: (() -> Unit)? = null,
    onToggleStabilization: (() -> Unit)? = null,
    onRunStress: (() -> Unit)? = null,
    onToggleLook: (() -> Unit)? = null,
    onCycleLookStrength: (() -> Unit)? = null,
    onToggleColourPipeline: (() -> Unit)? = null,
    onToggleDetail: ((String) -> Unit)? = null,
    onSaveSetting: ((String) -> Unit)? = null,
    onToggleBurst: (() -> Unit)? = null,
    onToggleSuperRes: (() -> Unit)? = null,
    onToggleDepth: (() -> Unit)? = null,
    onToggleDof: (() -> Unit)? = null,
    onToggleVideo: (() -> Unit)? = null,
    onOpenReedit: (() -> Unit)? = null,
    onRunBurstStress: (() -> Unit)? = null,
    onBack: (() -> Unit)? = null
) {
    val policy = state.policy(profile)
    MaterialTheme {
        Surface(modifier = Modifier.fillMaxSize()) {
            LazyColumn(modifier = Modifier.safeDrawingPadding().padding(16.dp).testTag(LIST_TAG)) {
                item {
                    Text("Redline ${BuildConfig.VERSION_NAME}", style = MaterialTheme.typography.headlineSmall)
                    Text("Capability probe", style = MaterialTheme.typography.bodyMedium)
                    if (onBack != null) {
                        OutlinedButton(onClick = onBack, modifier = Modifier.padding(top = 8.dp).testTag(BACK_TAG)) {
                            Text("Back to viewfinder")
                        }
                    }
                    if (profile != null) {
                        val e = profile.encoders
                        Text("${profile.manufacturer} ${profile.model}, Android API ${profile.sdkInt}")
                        Text("Encoders: HEVC Main10 ${e.hevcMain10}, AV1 ${e.av1}, APV ${e.apv}")
                        OutlinedButton(onClick = onShareReport, modifier = Modifier.padding(top = 8.dp)) {
                            Text("Share capability report")
                        }
                        if (onShareReportFile != null) {
                            OutlinedButton(onClick = onShareReportFile, modifier = Modifier.testTag(SHARE_FILE_TAG)) {
                                Text("Share report (.txt)")
                            }
                        }
                    }
                    val d = policy.defaults
                    val detected = if (d.tier != d.detectedTier) " (detected ${FeaturePolicy.tierName(d.detectedTier)})" else ""
                    Text(
                        "Capability tier ${FeaturePolicy.tierName(d.tier)}$detected",
                        style = MaterialTheme.typography.titleMedium,
                        modifier = Modifier.padding(top = 8.dp)
                    )
                }
                item {
                    SectionCard("Capture") {
                        val c = state.capture
                        Text("Shots ${c.shots}, failures ${c.failures}, DNG ${c.dngSaved}/${c.dngWanted}")
                        c.avgSaveMs?.let { Text("Shutter to saved: avg $it ms, max ${c.maxSaveMs} ms") }
                        c.last?.let { Text(it, style = MaterialTheme.typography.bodySmall) }
                        if (c.stressRequested > 0) {
                            val raw = if (c.stressRaw) ", RAW on" else ""
                            val gate = gateWord(c.stressGatePassed)
                            Text("Stress ${c.stressDone}/${c.stressRequested}, ${c.stressFailures} failed$raw (gate: $gate)")
                        }
                        if (onRunStress != null) {
                            OutlinedButton(onClick = onRunStress, enabled = !c.stressRunning, modifier = Modifier.padding(top = 8.dp)) {
                                Text("Run ${CaptureStats.STRESS_RUNS}-capture stress test")
                            }
                            Text(
                                "Runs on the viewfinder; files are fully written, then deleted. Uses the current RAW setting.",
                                style = MaterialTheme.typography.bodySmall
                            )
                        }
                    }
                }
                item {
                    SectionCard("Manual controls") {
                        val m = state.manual
                        val caps = m.caps
                        if (caps == null) {
                            Text("Ranges not read yet")
                        } else {
                            val mode = m.applied?.mode ?: m.settings.mode
                            Text("Mode ${mode.label}; offered ${caps.modes().joinToString { it.label }}")
                            Text("ISO ${caps.isoRange?.toList() ?: "not reported"}, shutter ${shutterRange(caps)}")
                            Text("Focus ${focusRange(caps)}, aperture ${caps.apertureLabel}")
                            Text("EV ${evRange(caps)}, AE lock ${caps.aeLockAvailable}, AWB lock ${caps.awbLockAvailable}")
                            val presets = caps.awbPresets.joinToString { ManualCaps.awbLabel(it) }
                            Text("WB presets ${presets.ifEmpty { "none" }}")
                            val outOfRange = m.resultViolationCount + m.appliedOutOfRange
                            Text("Clamps ${m.clampCount}, results checked ${m.resultsChecked}, out of range $outOfRange")
                            Text("Gate (every control within reported ranges): ${gateWord(m.gatePassed)}")
                            m.clampEvents.takeLast(3).forEach { Text("Clamped $it", style = MaterialTheme.typography.bodySmall) }
                            caps.hidden().forEach { (k, why) -> Text("$k: $why", style = MaterialTheme.typography.bodySmall) }
                        }
                        Text(
                            "Histogram: ${m.histogramSource ?: "-"}; level: ${m.levelSensor ?: "-"}",
                            style = MaterialTheme.typography.bodySmall
                        )
                    }
                }
                item {
                    SectionCard("Self-test") {
                        val report = state.effectiveSelfTest()
                        if (report == null) {
                            Text(if (state.selfTestRunning) "Running..." else "Not run yet")
                        } else {
                            val summary = when {
                                report.passed -> "passed"
                                report.complete -> "failed"
                                else -> "incomplete"
                            }
                            val again = if (state.selfTestRunning) " (running again...)" else ""
                            Text("Camera ${report.cameraId ?: "-"}: $summary$again")
                            report.checks.forEach { c -> Text("${statusWord(c.status)} ${c.label}: ${c.reason}") }
                        }
                        state.repeatStatus?.let { Text("Repeat: $it") }
                        OutlinedButton(onClick = onRunSelfTest, enabled = !state.selfTestRunning, modifier = Modifier.padding(top = 8.dp)) {
                            Text("Run self-test again")
                        }
                        if (onRepeatSelfTest != null) {
                            OutlinedButton(onClick = onRepeatSelfTest, enabled = !state.selfTestRunning) {
                                Text("Run self-test 100x")
                            }
                        }
                    }
                }
                item {
                    SectionCard("Viewfinder") {
                        val v = state.viewfinder
                        if (v == null) {
                            Text("Not opened yet")
                        } else {
                            Text("First frame ${v.firstFrameMs?.let { "$it ms" } ?: "-"} (gate < 1000 ms: ${gateWord(v.startGatePassed)})")
                            Text(
                                "Preview ${v.previewFps?.let { "%.1f".format(it) } ?: "-"} fps, " +
                                    "min ${v.previewFpsMin?.let { "%.1f".format(it) } ?: "-"} (gate >= 30: ${gateWord(v.fpsGatePassed)})"
                            )
                            Text("Stream ${v.previewSize ?: "-"} cropped to 3:2, AE ${v.aeFpsRange?.toList() ?: "auto"}")
                            Text(
                                "Stabilization ${v.previewStabilization}, zoom via ${v.zoomApi ?: "-"}, profile cache ${v.profileCache ?: "-"}"
                            )
                            v.droppedFrames?.let {
                                Text("Dropped frames $it of ${v.framesCounted ?: 0}, worst interval ${v.worstFrameIntervalMs ?: "-"} ms")
                            }
                            v.status?.let { Text(it, style = MaterialTheme.typography.bodySmall) }
                        }
                        if (onToggleStabilization != null) {
                            val next = v?.stabilizationOverride?.let { !it } ?: !policy.defaults.previewStabilizationOnByDefault
                            OutlinedButton(onClick = onToggleStabilization, modifier = Modifier.padding(top = 8.dp)) {
                                Text("Turn preview stabilization ${if (next) "on" else "off"} (default off)")
                            }
                        }
                        state.zoomPlan?.stops?.forEach { s ->
                            Text("${s.focalNote}: ${s.resolutionNote}", style = MaterialTheme.typography.bodySmall)
                        }
                    }
                }
                item {
                    SaveFormatsCard(state.saveFormats, onSaveSetting)
                }
                item {
                    ColourPipelineCard(state.colourPipeline, onToggleColourPipeline)
                    DetailCard(state.colourPipeline, onToggleDetail)
                }
                item {
                    BurstCard(state.burst, onToggleBurst, onRunBurstStress)
                }
                item {
                    SuperResCard(state.superRes, onToggleSuperRes)
                }
                item {
                    DofCard(state.dof, onToggleDof, onOpenReedit)
                }
                item {
                    DepthCard(state.depth, onToggleDepth)
                }
                if (!VideoReport.PARKED) {
                    item {
                        VideoCard(state.video, onToggleVideo)
                    }
                }
                item {
                    LookPreviewCard(state.lookPreview, onToggleLook, onCycleLookStrength)
                }
                item {
                    SectionCard("Feature combinations") {
                        val combos = state.effectiveCombos()
                        if (state.combos == null) Text("Checking...")
                        combos.forEach { c ->
                            Text("${comboWord(c.status)} ${c.label} [${c.source.label}]")
                            Text(c.reason, style = MaterialTheme.typography.bodySmall)
                        }
                    }
                }
                item {
                    SectionCard("Effective defaults") {
                        val d = policy.defaults
                        Text("Still path ${d.stillPath}, video ${d.videoFps} fps")
                        Text(
                            "Preview stabilization available ${d.previewStabilization}, " +
                                "on by default ${d.previewStabilizationOnByDefault}, stabilized 60 fps ${d.stabilized60fps}"
                        )
                        val q = state.quirks
                        Text("Quirks table ${q.source} v${q.version}, ${state.quirkDisables.size} feature(s) disabled")
                        if (state.forced.isNotEmpty()) Text("Forced failures (debug): ${state.forced.sorted().joinToString()}")
                        Text("Demotions", style = MaterialTheme.typography.titleSmall, modifier = Modifier.padding(top = 8.dp))
                        if (policy.demotions.isEmpty()) Text("None")
                        policy.demotions.forEach { Text("${it.feature}: ${it.from} -> ${it.to}. ${it.reason}") }
                        policy.notes.forEach { Text(it, style = MaterialTheme.typography.bodySmall) }
                    }
                }
                items(cameras) { c ->
                    CameraCard(c, calibrations[c.id], onShareCalibration, profile?.cameras?.firstOrNull { it.id == c.id })
                }
            }
        }
    }
}

const val LIST_TAG = "capability_list"
const val BACK_TAG = "back_to_viewfinder"
const val SHARE_FILE_TAG = "share_report_file"
const val LOOK_SECTION_TITLE = "Look preview"
const val LOOK_TOGGLE_TAG = "look_preview_toggle"
const val LOOK_STRENGTH_TAG = "look_preview_strength"

const val COLOUR_SECTION_TITLE = "Colour pipeline"
const val COLOUR_TOGGLE_TAG = "colour_pipeline_toggle"

/** B21: RAW colour pipeline state, profile, the on-device self-check (parity and neutral gates) and shot timings. */
@Composable
private fun ColourPipelineCard(r: ColourPipelineReport, onToggle: (() -> Unit)?) {
    SectionCard(COLOUR_SECTION_TITLE) {
        Text(ColourPipelineReport.LABEL, style = MaterialTheme.typography.bodySmall)
        Text(if (r.enabled) "On: stills are rendered from RAW (${r.lookName})" else "Off: ${r.whyOff()}")
        Text("Profile ${r.profileId ?: "-"} (${r.profileSource ?: "none"}); fallback: camera JPEG")
        Text("Native ${r.nativeVersion ?: "not loaded yet"}", style = MaterialTheme.typography.bodySmall)
        r.selfCheck?.let { c ->
            val f = { v: Double? -> v?.let { "%.3f".format(it) } ?: "-" }
            Text(
                "Self-check: mean dE2000 ${f(c.meanDe2000)}, max ${f(c.maxDe2000)} (max step ${c.maxStep8bit ?: "-"}/255), " +
                    "grey chroma ${f(c.greyChromaMax)}, Kotlin maths ${c.kotlinMathsMatch ?: "-"}, ${c.ms ?: "-"} ms"
            )
            Text("Gates: parity <= 1 dE2000 ${gateWord(c.parityPassed)}, neutrals ${gateWord(c.neutralPassed)}")
            c.error?.let { Text("Self-check error: $it", style = MaterialTheme.typography.bodySmall) }
        }
        val avg = if (r.rendered == 0) "-" else "${r.totalRenderMs / r.rendered}"
        val shot = if (r.rendered == 0) "-" else "${r.totalShotMs / r.rendered}"
        Text("Rendered ${r.rendered}, fallbacks ${r.fallbacks}; render avg $avg ms (max ${r.maxRenderMs}), shutter-to-saved avg $shot ms")
        r.last?.let { l ->
            val what = if (l.rendered) {
                "Last: ${l.outSize} CCT ${l.cct?.let { Math.round(it) } ?: "-"} K, warmth ${l.warmth?.let { "%.2f".format(it) }}, " +
                    "exposure ${l.exposureEv?.let { "%+.2f".format(it) }} EV (${l.exposureMethod}), ${l.timingsMs}"
            } else {
                "Last: camera JPEG (${l.fallbackReason})"
            }
            Text(what, style = MaterialTheme.typography.bodySmall)
        }
        if (onToggle != null) {
            OutlinedButton(onClick = onToggle, modifier = Modifier.padding(top = 8.dp).testTag(COLOUR_TOGGLE_TAG)) {
                Text("Turn colour pipeline ${if (r.userSetting) "off" else "on"} (default on when the self-check passes)")
            }
        }
    }
}

const val SAVE_FORMATS_SECTION_TITLE = "Save formats (B25)"

/** B25: save formats (persisted), Ultra HDR and DNG source, what this phone offers, and what the last still wrote. */
@Composable
private fun SaveFormatsCard(r: SaveFormatsReport, onChange: ((String) -> Unit)?) {
    SectionCard(SAVE_FORMATS_SECTION_TITLE) {
        val s = r.settings
        val caps = r.caps
        val e = caps?.let { s.effective(it) }
        Text("Save formats: ${s.format.label}" + if (s.format.photo) ", photo ${s.photoFormat.label}" else "")
        Text("Ultra HDR ${if (s.ultraHdr) "on" else "off"} (JPEG only, Android 14+), DNG source: ${s.dngSource.label}")
        e?.let { Text("In effect: ${it.label()}", style = MaterialTheme.typography.bodySmall) }
        e?.notes?.forEach { Text(it, style = MaterialTheme.typography.bodySmall) }
        Text(
            "DNG: full sensor, uncropped (no crop tag). A super-resolution shot's DNG is its first frame; a merge DNG keeps " +
                "the merge's extra precision.",
            style = MaterialTheme.typography.bodySmall
        )
        r.recent.lastOrNull()?.let { l ->
            Text(
                "Last: ${l.summary()}" + (l.photoBytes?.let { ", photo ${it / 1024} KB" } ?: "") +
                    (l.dngBytes?.let { ", DNG ${it / 1024} KB" } ?: "") + (l.gainmapMs?.let { ", gain map $it ms" } ?: ""),
                style = MaterialTheme.typography.bodySmall
            )
        }
        if (r.ultraHdrWritten + r.ultraHdrSkipped > 0) {
            Text(
                "Ultra HDR: ${r.ultraHdrWritten} written, ${r.ultraHdrSkipped} skipped" + (r.lastSkip?.let { " (last: $it)" } ?: ""),
                style = MaterialTheme.typography.bodySmall
            )
        }
        if (onChange != null) {
            val next = SaveFormatsUi.nextFormat(s.format)
            listOf(
                SaveFormatsUi.FORMAT to "Save formats: ${next.label}",
                SaveFormatsUi.PHOTO to "Photo: ${if (s.photoFormat == PhotoFormat.JPEG) "HEIF" else "JPEG"}",
                SaveFormatsUi.ULTRA_HDR to "Ultra HDR ${if (s.ultraHdr) "off" else "on"}",
                SaveFormatsUi.DNG_SOURCE to
                    "DNG source: ${if (s.dngSource == DngSource.SINGLE) DngSource.MERGE.label else DngSource.SINGLE.label}"
            ).forEach { (key, label) ->
                OutlinedButton(onClick = {
                    onChange(key)
                }, modifier = Modifier.padding(top = 4.dp).testTag(SaveFormatsUi.TAG_PREFIX + key)) {
                    Text("Switch to $label")
                }
            }
        }
    }
}

const val DETAIL_SECTION_TITLE = "Detail (B24)"
const val DETAIL_VIGNETTE = "vignette"
const val DETAIL_SHARPEN = "sharpen"
const val DETAIL_GRAIN = "grain"
const val DETAIL_DISTORTION = "distortion"
const val DETAIL_TOGGLE_TAG_PREFIX = "detail_toggle_"

/** B24: Picture Style (Standard only), the detail toggles and what the last still's detail stage did. */
@Composable
private fun DetailCard(r: ColourPipelineReport, onToggle: ((String) -> Unit)?) {
    SectionCard(DETAIL_SECTION_TITLE) {
        Text(ColourPipelineReport.DETAIL_LABEL, style = MaterialTheme.typography.bodySmall)
        Text("Picture Style: ${r.pictureStyle ?: "Standard"} (the only style fitted)")
        r.pictureStylesNote?.let { Text("Other styles: $it", style = MaterialTheme.typography.bodySmall) }
        r.detailError?.let { Text("Detail asset not loaded: $it", style = MaterialTheme.typography.bodySmall) }
        val d = r.detailSettings
        val word = { on: Boolean -> if (on) "on" else "off" }
        Text(
            "Vignette ${word(d.vignette)}, sharpening ${word(d.sharpen)}, grain ${word(d.grain)}, " +
                "distortion (RAW feel) ${word(d.distortion)}"
        )
        r.last?.detail?.let { l ->
            Text(
                "Last: ${l.stopMm} mm, vignette corner ${l.vignetteCornerEv?.let { "%+.2f EV".format(it) } ?: "off"}, " +
                    "grain ISO ${l.grainIso?.let { Math.round(it) } ?: "-"}, detail ${l.timingsMs["total"] ?: "-"} ms" +
                    (l.error?.let { " (error: $it)" } ?: ""),
                style = MaterialTheme.typography.bodySmall
            )
        }
        if (onToggle != null) {
            listOf(
                DETAIL_VIGNETTE to "Vignette ${word(!d.vignette)}",
                DETAIL_SHARPEN to "Sharpening ${word(!d.sharpen)}",
                DETAIL_GRAIN to "Grain ${word(!d.grain)}",
                DETAIL_DISTORTION to "Distortion (RAW feel) ${word(!d.distortion)}"
            ).forEach { (key, label) ->
                OutlinedButton(onClick = {
                    onToggle(key)
                }, modifier = Modifier.padding(top = 4.dp).testTag(DETAIL_TOGGLE_TAG_PREFIX + key)) {
                    Text("Turn $label")
                }
            }
        }
    }
}

const val BURST_SECTION_TITLE = "Burst merge"
const val BURST_TOGGLE_TAG = "burst_merge_toggle"
const val BURST_STRESS_TAG = "burst_merge_stress"

/** B22: RAW burst merge state, native self-check, the last shot's frames/alignment/timings, queue, shutter, gates. */
@Composable
private fun BurstCard(r: BurstReport, onToggle: (() -> Unit)?, onRunStress: (() -> Unit)?) {
    SectionCard(BURST_SECTION_TITLE) {
        Text(BurstReport.LABEL, style = MaterialTheme.typography.bodySmall)
        Text(if (r.enabled) "On: stills merge a RAW burst while it is captured" else "Off: ${r.whyOff()}")
        val f = { v: Double? -> v?.let { "%.3f".format(it) } ?: "-" }
        Text(
            "Self-check: aligned ${f(r.selfCheckAligned)}, noise reduction ${f(r.selfCheckNoiseRatio)}x, " +
                "${r.selfCheckMs?.let { Math.round(it) } ?: "-"} ms${r.selfCheckError?.let { " ($it)" } ?: ""}",
            style = MaterialTheme.typography.bodySmall
        )
        Text(
            "Memory pool ${r.poolFrames ?: "-"} frames x ${r.frameMb?.let {
                "%.0f".format(it)
            } ?: "-"} MB; peak per burst ${"%.0f".format(r.peakResidentMb)} MB (${r.streamMaxResidentFrames} frames + " +
                "${"%.0f".format(r.peakNativeMb)} MB merge); workers ${r.workerThreads ?: "-"} threads, nice ${r.workerNice ?: "-"}",
            style = MaterialTheme.typography.bodySmall
        )
        if (r.framesByLight.isNotEmpty()) {
            Text(
                "Frames by light: " + r.framesByLight.entries.joinToString { (k, v) -> "$k ${v[2]}-${v[3]} (${v[0]} shots)" },
                style = MaterialTheme.typography.bodySmall
            )
        }
        val avg = if (r.mergedShots == 0) "-" else "${r.totalSaveMs / r.mergedShots}"
        Text(
            "Merged ${r.mergedShots}, single-frame ${r.singleShots}, fallbacks ${r.fallbacks}; frames requested ${r.framesRequested}, " +
                "captured ${r.framesCaptured}, merged ${r.framesMerged}; shutter-to-saved avg $avg ms (max ${r.maxSaveMs})"
        )
        if (r.singleReasons.isNotEmpty()) Text("Single-frame because: ${r.singleReasons}", style = MaterialTheme.typography.bodySmall)
        if (r.queuedShots > 0) {
            Text(
                "Queued shots (not in the gate) ${r.queuedShots}: avg ${r.queuedTotalMs / r.queuedShots} ms, max ${r.queuedMaxMs} ms; " +
                    "camera JPEG ${r.cameraJpegShots}",
                style = MaterialTheme.typography.bodySmall
            )
        }
        Text(
            "Queue ${r.queueDepth} (max ${r.maxQueueDepth}); presses ${r.presses}, blocked ${r.shutterBlocked}, " +
                "waited ${r.shutterWaits} (max ${r.maxShutterWaitMs} ms)"
        )
        r.last?.let { l ->
            Text(
                "Last: ${l.plan.frames} planned (${l.plan.light ?: "-"}) / ${l.framesCaptured} captured / ${l.framesMerged} merged " +
                    "at ${l.stopMm} mm, " +
                    "ISO ${l.plan.iso}, ${l.plan.exposureNs / 1000} us, ${"%.2f".format(
                        l.plan.underEv
                    )} EV under, ref ${l.reference ?: "-"}, " +
                    "shift ${l.meanDispPx?.let { "%.1f".format(it) } ?: "-"} px, rejected ${f(l.rejectedFraction)}" +
                    (l.fallbackReason?.let { " · fallback: $it" } ?: "") + (l.plan.singleReason?.let { " · single: $it" } ?: ""),
                style = MaterialTheme.typography.bodySmall
            )
            if (l.timingsMs.isNotEmpty()) Text("Stages ${l.timingsMs}", style = MaterialTheme.typography.bodySmall)
            l.streaming?.let { st ->
                Text(
                    "Streaming: ${st.framesMergedDuringCapture} merged during capture, tail ${st.mergeTailMs} ms, " +
                        "backlog max ${st.maxBacklog}, resident max ${st.maxResidentFrames} frames, ${st.threads} threads",
                    style = MaterialTheme.typography.bodySmall
                )
            }
        }
        Text(
            "Gates: 24/35 mm save < 3 s ${gateWord(r.saveGate)} ${r.gateStops}, no shutter blocking ${gateWord(r.shutterGate)}"
        )
        if (r.stressRequested > 0) {
            Text(
                "Burst stress ${r.stressDone}/${r.stressRequested}, failures ${r.stressFailures}, blocked ${r.stressBlocked}, " +
                    "max queue ${r.stressMaxQueue}${if (r.stressRunning) " (running)" else ""}"
            )
        }
        if (onToggle != null) {
            OutlinedButton(onClick = onToggle, modifier = Modifier.padding(top = 8.dp).testTag(BURST_TOGGLE_TAG)) {
                Text("Turn burst merge ${if (r.userSetting) "off" else "on"} (default on when its checks pass)")
            }
        }
        if (onRunStress != null) {
            OutlinedButton(
                onClick = onRunStress,
                enabled = !r.stressRunning,
                modifier = Modifier.padding(top = 8.dp).testTag(BURST_STRESS_TAG)
            ) {
                Text("Run burst stress (${BurstReport.STRESS_SHOTS} rapid shots, files deleted)")
            }
        }
    }
}

const val SUPER_RES_SECTION_TITLE = "Super-resolution (50/70 mm)"
const val SUPER_RES_TOGGLE_TAG = "super_res_toggle"

/** B23: super-resolution state, native self-check, the last 50/70 mm shot (merged or upscaled and why), gates. */
@Composable
private fun SuperResCard(r: SuperResReport, onToggle: (() -> Unit)?) {
    SectionCard(SUPER_RES_SECTION_TITLE) {
        Text(SuperResReport.LABEL, style = MaterialTheme.typography.bodySmall)
        Text(if (r.enabled) "On: 50/70 mm stills merge 8-12 frames onto a 3000x2000 grid" else "Off: ${r.whyOff()}")
        val f = { v: Double? -> v?.let { "%.3f".format(it) } ?: "-" }
        Text(
            "Self-check: gain ${f(r.selfCheckGain)}x vs one frame, flow error ${f(r.selfCheckFlowErrorPx)} px, " +
                "coverage ${f(r.selfCheckCoverage)}, ${r.selfCheckMs?.let { Math.round(it) } ?: "-"} ms" +
                (r.selfCheckError?.let { " ($it)" } ?: ""),
            style = MaterialTheme.typography.bodySmall
        )
        Text("Shots ${r.shots}: merged ${r.mergedShots}, upscaled ${r.upscaledShots}; max shutter-to-saved ${r.maxSaveMs} ms")
        if (r.upscaleReasons.isNotEmpty()) Text("Upscaled because: ${r.upscaleReasons}", style = MaterialTheme.typography.bodySmall)
        r.last?.let { l ->
            Text(
                "Last: ${l.stopMm} mm, ${if (l.merged) "${l.framesMerged} frames merged" else "upscaled"} " +
                    "to ${l.outWidth}x${l.outHeight}, " +
                    "coverage ${f(l.coverage)}, kernel ${f(l.sigmaG)}, sub-pixel ${f(l.meanSubpixPx)} px, " +
                    "rejected ${f(l.rejectedFraction)}, model ${f(l.modelResolved)}" +
                    ((l.fallbackReason ?: l.decision.reason)?.let { " · $it" } ?: ""),
                style = MaterialTheme.typography.bodySmall
            )
            if (l.timingsMs.isNotEmpty()) Text("Stages ${l.timingsMs}", style = MaterialTheme.typography.bodySmall)
        }
        Text("Gates: 50/70 mm save < 5 s ${gateWord(r.saveGate)} ${r.gateStops}, resolution gain (self-check) ${f(r.selfCheckGain)}")
        if (onToggle != null) {
            OutlinedButton(onClick = onToggle, modifier = Modifier.padding(top = 8.dp).testTag(SUPER_RES_TOGGLE_TAG)) {
                Text("Turn super-resolution ${if (r.userSetting) "off" else "on"} (default on when its self-check passes)")
            }
        }
    }
}

const val DEPTH_SECTION_TITLE = "Depth"
const val DEPTH_TOGGLE_TAG = "depth_toggle"
const val DEPTH_STATUS_TAG = "depth_status"

/** B30: depth sidecars on/off and one status line (delegate, last depth ms and confidence, or why it skipped). */
@Composable
private fun DepthCard(r: DepthReport, onToggle: (() -> Unit)?) {
    SectionCard(DEPTH_SECTION_TITLE) {
        Text(r.statusLine(), modifier = Modifier.testTag(DEPTH_STATUS_TAG))
        if (onToggle != null) {
            OutlinedButton(onClick = onToggle, modifier = Modifier.padding(top = 8.dp).testTag(DEPTH_TOGGLE_TAG)) {
                Text("Turn depth ${if (r.enabled) "off" else "on"} (default on; runs after the photo is saved)")
            }
        }
    }
}

const val VIDEO_SECTION_TITLE = "Video"
const val VIDEO_TOGGLE_TAG = "video_toggle"
const val VIDEO_STATUS_TAG = "video_status"

/** B40: video on/off (default on), what the last session ran at, the chain timing gate and the recordings. */
@Composable
private fun VideoCard(r: VideoReport, onToggle: (() -> Unit)?) {
    SectionCard(VIDEO_SECTION_TITLE) {
        Text(r.summary(), modifier = Modifier.testTag(VIDEO_STATUS_TAG))
        val lines = listOfNotNull(
            r.encoder?.let { "Encoder $it${if (r.encoderHardware == true) " (hardware)" else ""}" },
            r.tonemapNote?.let { "Tonemap ${r.tonemapMode}: $it (result: ${r.tonemapResultMode ?: "-"})" },
            r.lookNote?.let { "Look: $it; intermediate ${r.intermediate ?: "-"}" },
            r.chain?.let { c ->
                "Chain ${c.framesMeasured} frames: p50 ${c.p50Ms?.let {
                    "%.2f".format(it)
                }} / p95 ${c.p95Ms?.let { "%.2f".format(it) }} / " +
                    "max ${c.maxMs?.let { "%.2f".format(it) }} ms (gate <= ${VideoReport.GATE_MS} ms; ${r.timerMethod})"
            },
            r.audio?.let { "Audio: $it" },
            if (r.recordings.isEmpty()) {
                null
            } else {
                "Recordings: " +
                    r.recordings.joinToString { "${it.durationMs / 1000.0} s, ${it.framesDropped} dropped" }
            },
            r.errors.lastOrNull()?.let { "Last error: $it" }
        )
        lines.forEach { Text(it, style = MaterialTheme.typography.bodySmall) }
        if (onToggle != null) {
            OutlinedButton(onClick = onToggle, modifier = Modifier.padding(top = 8.dp).testTag(VIDEO_TOGGLE_TAG)) {
                Text("Turn video ${if (r.userSetting) "off" else "on"} (default on)")
            }
        }
    }
}

const val DOF_SECTION_TITLE = "Simulated depth of field"
const val DOF_TOGGLE_TAG = "dof_toggle"
const val DOF_STATUS_TAG = "dof_status"
const val DOF_REEDIT_TAG = "dof_reedit"

/** B31: simulated depth of field on/off (default on), its status line, and the re-edit screen. */
@Composable
private fun DofCard(r: DofReport, onToggle: (() -> Unit)?, onReedit: (() -> Unit)?) {
    SectionCard(DOF_SECTION_TITLE) {
        Text(r.statusLine(), modifier = Modifier.testTag(DOF_STATUS_TAG))
        Text(
            "Stills rendered from RAW get the chosen aperture's blur (dial on the viewfinder); low depth confidence, rapid fire " +
                "or memory pressure save the still sharp. ${r.vignetteNote}.",
            style = MaterialTheme.typography.bodySmall
        )
        if (onToggle != null) {
            OutlinedButton(onClick = onToggle, modifier = Modifier.padding(top = 8.dp).testTag(DOF_TOGGLE_TAG)) {
                Text("Turn simulated DOF ${if (r.enabled) "off" else "on"} (default on)")
            }
        }
        if (onReedit != null) {
            OutlinedButton(onClick = onReedit, modifier = Modifier.padding(top = 8.dp).testTag(DOF_REEDIT_TAG)) {
                Text("Re-edit aperture / focus of a recent shot")
            }
        }
    }
}

/** B20: GPU look preview state, capabilities, LUT-pass timing and the <= 8 ms gate. */
@Composable
private fun LookPreviewCard(r: LookPreviewReport, onToggle: (() -> Unit)?, onCycleStrength: (() -> Unit)?) {
    SectionCard(LOOK_SECTION_TITLE) {
        Text(LookPreviewReport.LABEL, style = MaterialTheme.typography.bodySmall)
        val state = when {
            r.active -> "On: viewfinder renders through the GPU LUT"
            r.enabled -> "On (applies when the viewfinder is open)"
            else -> "Off: ${r.whyOff()}"
        }
        Text(state)
        r.glVersion?.let { Text("$it; ${r.glRenderer ?: "-"}") }
        if (r.available != null) {
            Text("Float linear ${r.floatLinear}, half-float colour buffer ${r.halfFloatColorBuffer}, OES ESSL3 ${r.externalEssl3}")
        }
        Text("LUT ${r.lutName ?: "-"} ${r.lutSize?.let { "$it^3" } ?: ""} ${r.lutFormat ?: ""}".trim())
        Text("Native ${r.nativeVersion ?: r.nativeError ?: "not loaded yet"}")
        r.selfCheckMaxErrorSteps?.let { Text("GPU self-check: max error $it/255") }
        val t = r.timing
        val ms = { v: Double? -> v?.let { "%.2f".format(it) } ?: "-" }
        Text(
            "LUT pass ${t.framesMeasured} frames, p50 ${ms(t.p50Ms)} ms, p95 ${ms(t.p95Ms)} ms, max ${ms(t.maxMs)} ms " +
                "(gate <= 8 ms: ${gateWord(r.gateLutLe8Ms)})"
        )
        Text("Timer ${r.timerMethod ?: "-"}", style = MaterialTheme.typography.bodySmall)
        r.displayDropped?.let { Text("Displayed frames ${r.displayFrames ?: 0}, dropped $it", style = MaterialTheme.typography.bodySmall) }
        r.runtimeError?.let { Text("Runtime error: $it", style = MaterialTheme.typography.bodySmall) }
        if (onToggle != null) {
            OutlinedButton(onClick = onToggle, modifier = Modifier.padding(top = 8.dp).testTag(LOOK_TOGGLE_TAG)) {
                Text("Turn look preview ${if (r.userSetting) "off" else "on"} (default on)")
            }
        }
        if (onCycleStrength != null && r.enabled) {
            OutlinedButton(onClick = onCycleStrength, modifier = Modifier.testTag(LOOK_STRENGTH_TAG)) {
                Text("Look strength ${(r.strength * 100).toInt()}% (tap to change)")
            }
        }
    }
}

private fun gateWord(ok: Boolean?): String = when (ok) {
    null -> "not measured"
    true -> "pass"
    false -> "FAIL"
}

private fun shutterRange(c: ManualCaps): String {
    val l = c.shutterLadder
    if (l.isEmpty()) return "not reported"
    return "${ManualMath.shutterLabel(l.first())} to ${ManualMath.shutterLabel(l.last())}"
}

private fun evRange(c: ManualCaps): String {
    val l = c.evLadder
    if (l.isEmpty()) return "not offered"
    return "${ManualMath.evLabel(l.first().ev)} to ${ManualMath.evLabel(l.last().ev)}"
}

private fun focusRange(c: ManualCaps): String {
    val m = c.minFocusDiopters ?: return "not reported"
    if (!c.manualFocus) return "fixed or auto only ($m D)"
    return "∞ to ${ManualMath.focusLabel(m, m, c.metricFocus)} ($m D, ${c.minFocusSource}, ${c.focusCalibration ?: "?"})"
}

private fun statusWord(s: CheckStatus): String = when (s) {
    CheckStatus.PASS -> "PASS"
    CheckStatus.FAIL -> "FAIL"
    CheckStatus.SKIPPED -> "SKIPPED"
}

private fun comboWord(s: ComboStatus): String = when (s) {
    ComboStatus.SUPPORTED -> "Supported"
    ComboStatus.UNSUPPORTED -> "Unsupported"
    ComboStatus.UNKNOWN -> "Unknown"
}

@Composable
private fun SectionCard(title: String, content: @Composable () -> Unit) {
    Card(modifier = Modifier.padding(top = 12.dp)) {
        Column(modifier = Modifier.padding(12.dp)) {
            Text(title, style = MaterialTheme.typography.titleMedium)
            content()
        }
    }
}

@Composable
private fun CameraCard(c: CameraFacts, cal: FactoryCalibration?, onShare: (FactoryCalibration) -> Unit, full: CameraProfile? = null) {
    Card(modifier = Modifier.padding(top = 12.dp)) {
        Column(modifier = Modifier.padding(12.dp)) {
            Text("Camera ${c.id} (${c.facing}) - tier ${TierRules.tierOf(c)}", style = MaterialTheme.typography.titleMedium)
            Text("Level ${c.hardwareLevel}, RAW ${c.hasRaw}, manual ${c.hasManualSensor}, 10-bit ${c.hasTenBit}")
            Text("Ultra-high-res ${c.hasUltraHighRes}, depth ${c.hasDepthOutput}, true 24p ${TierRules.supportsTrue24p(c)}")
            Text("Max JPEG ${c.maxJpegWidth}x${c.maxJpegHeight}")
            Text("Equivalent focal ${c.equivalentFocalLengthsMm.joinToString { "%.1fmm".format(it) }}")
            if (c.physicalIds.isNotEmpty()) Text("Physical cameras ${c.physicalIds.joinToString()}")
            full?.lenses?.forEach { l ->
                val f = l.apertures.minOrNull()?.let { " f/$it" }.orEmpty()
                val ois = if (l.hasOis) ", OIS" else ""
                val focus = if (l.fixedFocus == true) ", fixed focus" else ""
                Text(
                    "Lens ${l.cameraId}: ${"%.1f".format(l.equivalentDiagonalMm)}mm eq " +
                        "(3:2 ${"%.1f".format(l.equivalent32Mm)}mm)$f$ois$focus"
                )
            }
            full?.let { p ->
                p.isoRange?.let { Text("ISO ${it.first}-${it.second}") }
                if (p.dynamicRangeProfiles.isNotEmpty()) Text("Dynamic range ${p.dynamicRangeProfiles.joinToString()}")
                if (p.extensions.isNotEmpty()) Text("Extensions ${p.extensions.joinToString()}")
            }
            val hasCal = cal?.hasColorCalibration == true
            val via = if (cal != null && cal.sourceCameraId != c.id) " (from physical camera ${cal.sourceCameraId})" else ""
            Text("Factory colour calibration ${if (hasCal) "yes" else "no"}$via")
            if (cal != null) {
                OutlinedButton(onClick = { onShare(cal) }, modifier = Modifier.padding(top = 8.dp)) {
                    Text("Share calibration")
                }
            }
        }
    }
}
