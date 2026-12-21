package app.organicmaps.settings

import android.os.Bundle
import android.text.format.Formatter
import android.view.LayoutInflater
import android.view.View
import android.view.ViewGroup
import android.widget.Button
import android.widget.LinearLayout
import android.widget.TextView
import androidx.appcompat.widget.SwitchCompat
import androidx.core.view.ViewCompat
import androidx.core.widget.doAfterTextChanged
import app.organicmaps.R
import app.organicmaps.base.BaseMwmFragment
import app.organicmaps.sdk.Framework
import app.organicmaps.sdk.util.concurrency.ThreadPool
import app.organicmaps.sdk.util.concurrency.UiThread
import app.organicmaps.util.WindowInsetUtils.ScrollableContentInsetsListener
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import com.google.android.material.slider.Slider
import com.google.android.material.textfield.TextInputEditText
import com.google.android.material.textfield.TextInputLayout
import java.text.DateFormat
import java.util.Date

// Settings sub-screen for the custom raster background tiles (XYZ {z}/{x}/{y} source).
// Values are persisted in the C++ core (not SharedPreferences); the layer is rendered when the
// "enabled" switch is on. Edits are applied together in onPause() when the user leaves the screen,
// or right before an offline download, which uses the values shown here.
//
// Offline: "Download the displayed area" saves the area as a named zone in the offline store, which
// the cache never evicts. The zones are listed below it (Show / Update / Delete), with the space used
// by all of them and the free space on the phone.
class BgTilesSettingsFragment : BaseMwmFragment() {

    private lateinit var enabledSwitch: SwitchCompat
    private lateinit var urlInputLayout: TextInputLayout
    private lateinit var urlField: TextInputEditText
    private lateinit var cacheSizeSlider: Slider
    private lateinit var cacheSizeLabel: TextView
    private lateinit var opacitySlider: Slider
    private lateinit var opacityLabel: TextView
    private lateinit var maxZoomSlider: Slider
    private lateinit var maxZoomLabel: TextView
    private lateinit var prefetchButton: Button
    private lateinit var prefetchStatus: TextView
    private lateinit var offlineUsage: TextView
    private lateinit var zonesContainer: LinearLayout
    private lateinit var zonesEmpty: TextView

    // A zone deletion runs on a worker thread: no other zone action meanwhile.
    private var deleting = false
    // Last download state seen by the poller, to refresh the zone list when a download ends.
    private var wasRunning = false

    // A downloaded zone, parsed from Framework.nativeGetBackgroundTilesZones.
    private data class Zone(
        val id: Int,
        val minZoom: Int,
        val maxZoom: Int,
        val tiles: Long,
        val storedTiles: Long,
        val bytes: Long,
        val timeSec: Long,
        val currentSource: Boolean,
        val downloading: Boolean,
        val name: String,
    ) {
        val complete: Boolean
            get() = storedTiles >= tiles
    }

    private val currentUrl: String
        get() = urlField.text.toString().trim()

    // The URL is validated only when the layer is enabled (a disabled layer is never rendered, so the
    // URL may stay empty/unset). Closing is always allowed: an invalid config simply isn't applied
    // (see onPause), and the field is highlighted in red as feedback.
    private val isConfigValid: Boolean
        get() = !enabledSwitch.isChecked || Framework.nativeIsWellFormedBackgroundTilesUrl(currentUrl)

    // Refreshes the offline download status twice a second while it runs and the screen is shown.
    // The download itself runs in the core and goes on when the screen is closed.
    private val progressPoller = object : Runnable {
        override fun run() {
            val running = refreshPrefetchStatus()
            if (running != wasRunning) {
                // A download started or ended: its zone row and the used space changed.
                wasRunning = running
                refreshZones()
            }
            if (running) {
                view?.postDelayed(this, PROGRESS_POLL_MS)
            }
        }
    }

    override fun onCreateView(inflater: LayoutInflater, container: ViewGroup?, savedInstanceState: Bundle?): View =
        inflater.inflate(R.layout.fragment_bg_tiles_settings, container, false)

    override fun onViewCreated(view: View, savedInstanceState: Bundle?) {
        super.onViewCreated(view, savedInstanceState)

        ViewCompat.setOnApplyWindowInsetsListener(view, ScrollableContentInsetsListener(view))

        enabledSwitch = view.findViewById(R.id.bg_tiles_enabled)
        urlInputLayout = view.findViewById(R.id.bg_tiles_url_input)
        urlField = view.findViewById(R.id.bg_tiles_url)
        cacheSizeSlider = view.findViewById(R.id.bg_tiles_size)
        cacheSizeLabel = view.findViewById(R.id.bg_tiles_size_value)
        opacitySlider = view.findViewById(R.id.bg_tiles_opacity)
        opacityLabel = view.findViewById(R.id.bg_tiles_opacity_value)
        maxZoomSlider = view.findViewById(R.id.bg_tiles_max_zoom)
        maxZoomLabel = view.findViewById(R.id.bg_tiles_max_zoom_value)
        prefetchButton = view.findViewById(R.id.bg_tiles_prefetch)
        prefetchStatus = view.findViewById(R.id.bg_tiles_prefetch_status)
        offlineUsage = view.findViewById(R.id.bg_tiles_offline_usage)
        zonesContainer = view.findViewById(R.id.bg_tiles_zones)
        zonesEmpty = view.findViewById(R.id.bg_tiles_zones_empty)

        // Initial values come from the core; on configuration change Android's view-state restore
        // overlays the in-flight UI values on top of these, which is the intended behavior.
        val isEnabled = Framework.nativeIsBackgroundTilesEnabled()
        enabledSwitch.isChecked = isEnabled
        urlField.setText(Framework.nativeGetBackgroundTilesUrl())
        // Clamp to the slider range to be safe at the JNI boundary: Slider.setValue throws if the
        // value is outside [valueFrom, valueTo].
        val cacheSizeMb = Framework.nativeGetBackgroundTilesCacheSizeMB()
        cacheSizeSlider.value = cacheSizeMb.toFloat().coerceIn(cacheSizeSlider.valueFrom, cacheSizeSlider.valueTo)
        cacheSizeLabel.text = "${cacheSizeSlider.value.toInt()}"
        val opacityPct = Framework.nativeGetBackgroundTilesAreaOpacity()
        opacitySlider.value = opacityPct.toFloat().coerceIn(opacitySlider.valueFrom, opacitySlider.valueTo)
        opacityLabel.text = "${opacitySlider.value.toInt()}"
        val maxZoom = Framework.nativeGetBackgroundTilesMaxZoom()
        maxZoomSlider.value = maxZoom.toFloat().coerceIn(maxZoomSlider.valueFrom, maxZoomSlider.valueTo)
        maxZoomLabel.text = "${maxZoomSlider.value.toInt()}"

        updateFieldsEnabled(isEnabled)

        enabledSwitch.setOnCheckedChangeListener { _, isChecked ->
            updateFieldsEnabled(isChecked)
            refreshValidation()
        }
        urlField.doAfterTextChanged { refreshValidation() }
        cacheSizeSlider.bindValueLabel(cacheSizeLabel)
        opacitySlider.bindValueLabel(opacityLabel)
        maxZoomSlider.bindValueLabel(maxZoomLabel)
        prefetchButton.setOnClickListener { onPrefetchClicked() }

        refreshValidation()
    }

    override fun onResume() {
        super.onResume()
        // Show the state of a download started earlier (it may still run, or have ended meanwhile).
        wasRunning = isPrefetchRunning()
        refreshZones()
        view?.removeCallbacks(progressPoller)
        view?.post(progressPoller)
    }

    override fun onPause() {
        view?.removeCallbacks(progressPoller)
        applySettings()
        super.onPause()
    }

    // Persists and applies the values shown on screen. A malformed config is not applied: the
    // previously saved settings stay intact. The maximum zoom does not depend on the URL.
    private fun applySettings() {
        if (isConfigValid) {
            Framework.nativeSetBackgroundTiles(
                enabledSwitch.isChecked,
                currentUrl,
                cacheSizeSlider.value.toInt(),
                opacitySlider.value.toInt(),
            )
        }
        Framework.nativeSetBackgroundTilesMaxZoom(maxZoomSlider.value.toInt())
    }

    // Grey out the URL / cache-size / opacity / zoom fields when the layer is disabled; their values
    // are kept. The download button stays usable while a download runs, to cancel it.
    private fun updateFieldsEnabled(enabled: Boolean) {
        urlField.isEnabled = enabled
        cacheSizeSlider.isEnabled = enabled
        opacitySlider.isEnabled = enabled
        maxZoomSlider.isEnabled = enabled
        prefetchButton.isEnabled = enabled || isPrefetchRunning()
    }

    private fun refreshValidation() {
        urlInputLayout.error = if (isConfigValid) null else getString(R.string.pref_bg_tiles_url_error)
    }

    // Start (after a confirmation showing the tile count, the space and the zone name) or cancel the
    // offline download.
    private fun onPrefetchClicked() {
        if (isPrefetchRunning()) {
            Framework.nativeCancelBackgroundTilesPrefetch()
            refreshPrefetchStatus()
            return
        }
        if (deleting) {
            showStatus(getString(R.string.pref_bg_tiles_zone_busy))
            return
        }

        // The download uses the URL and maximum zoom shown on this screen: apply them first.
        applySettings()
        if (!enabledSwitch.isChecked || !isConfigValid) {
            showStatus(getString(R.string.pref_bg_tiles_prefetch_unavailable))
            return
        }

        val tileCount = Framework.nativeCountBackgroundTilesForPrefetch()
        if (tileCount > MAX_PREFETCH_TILES) {
            showStatus(getString(R.string.pref_bg_tiles_prefetch_too_many, tileCount, MAX_PREFETCH_TILES))
            return
        }

        // The locality name and the used space need map data and a scan of the store: off the UI thread.
        // The viewport is only read here, on the UI thread.
        val center = Framework.nativeGetScreenRectCenter()
        ThreadPool.getWorker().execute {
            val suggestedName = Framework.nativeGetBackgroundTilesZoneSuggestedName(center[0], center[1])
            val usage = Framework.nativeGetBackgroundTilesOfflineUsage()
            UiThread.run {
                if (isAdded) {
                    showDownloadDialog(tileCount, suggestedName, usage[0], usage[1])
                }
            }
        }
    }

    private fun showDownloadDialog(tileCount: Long, suggestedName: String, usedBytes: Long, freeBytes: Long) {
        val content = layoutInflater.inflate(R.layout.dialog_bg_tiles_zone_name, null)
        content.findViewById<TextView>(R.id.zone_dialog_message).text = getString(
            R.string.pref_bg_tiles_prefetch_confirm,
            tileCount,
            maxZoomSlider.value.toInt(),
            Formatter.formatShortFileSize(requireContext(), usedBytes),
            Formatter.formatShortFileSize(requireContext(), freeBytes),
        )
        // Prefilled with the nearest locality, or the date; the user names the zone as they like.
        val defaultName = getString(
            R.string.pref_bg_tiles_zone_default_name,
            DateFormat.getDateInstance(DateFormat.MEDIUM).format(Date()),
        )
        val nameField = content.findViewById<TextInputEditText>(R.id.zone_dialog_name)
        nameField.setText(suggestedName.ifBlank { defaultName })
        nameField.selectAll()

        MaterialAlertDialogBuilder(requireActivity(), R.style.MwmTheme_AlertDialog)
            .setTitle(R.string.pref_bg_tiles_prefetch_start)
            .setView(content)
            .setPositiveButton(R.string.download) { _, _ ->
                startZoneDownload(nameField.text.toString().trim().ifEmpty { defaultName })
            }
            .setNegativeButton(R.string.cancel, null)
            .show()
    }

    private fun startZoneDownload(name: String) {
        if (!Framework.nativeStartBackgroundTilesZoneDownload(name)) {
            showStatus(getString(R.string.pref_bg_tiles_prefetch_unavailable))
            return
        }
        startPolling()
    }

    private fun startPolling() {
        view?.removeCallbacks(progressPoller)
        view?.post(progressPoller)
    }

    // ---- Downloaded zones ----

    // Rebuilds the zone rows from the core (fast: the list is in memory), then the used space.
    private fun refreshZones() {
        if (!isAdded) {
            return
        }
        val zones = Framework.nativeGetBackgroundTilesZones().mapNotNull { parseZone(it) }
        zonesContainer.removeAllViews()
        zonesEmpty.visibility = if (zones.isEmpty()) View.VISIBLE else View.GONE
        val busy = isPrefetchRunning() || deleting
        for (zone in zones) {
            zonesContainer.addView(makeZoneRow(zone, busy))
        }
        refreshUsage()
    }

    // "id \t minZoom \t maxZoom \t tiles \t storedTiles \t bytes \t time \t currentSource \t downloading \t name"
    private fun parseZone(row: String): Zone? {
        val f = row.split('\t', limit = 10)
        if (f.size != 10) {
            return null
        }
        return try {
            Zone(
                id = f[0].toInt(),
                minZoom = f[1].toInt(),
                maxZoom = f[2].toInt(),
                tiles = f[3].toLong(),
                storedTiles = f[4].toLong(),
                bytes = f[5].toLong(),
                timeSec = f[6].toLong(),
                currentSource = f[7] == "1",
                downloading = f[8] == "1",
                name = f[9],
            )
        } catch (e: NumberFormatException) {
            null
        }
    }

    private fun makeZoneRow(zone: Zone, busy: Boolean): View {
        val row = layoutInflater.inflate(R.layout.item_bg_tiles_zone, zonesContainer, false)
        row.findViewById<TextView>(R.id.zone_name).text = zone.name

        val date = if (zone.timeSec > 0) {
            DateFormat.getDateInstance(DateFormat.MEDIUM).format(Date(zone.timeSec * 1000))
        } else {
            getString(R.string.pref_bg_tiles_zone_never_finished)
        }
        val lines = mutableListOf(
            getString(
                R.string.pref_bg_tiles_zone_details,
                Formatter.formatShortFileSize(requireContext(), zone.bytes),
                date,
                zone.minZoom,
                zone.maxZoom,
            ),
        )
        when {
            zone.downloading -> lines.add(getString(R.string.pref_bg_tiles_zone_downloading))
            !zone.complete -> lines.add(getString(R.string.pref_bg_tiles_zone_incomplete, zone.tiles - zone.storedTiles))
        }
        if (!zone.currentSource) {
            lines.add(getString(R.string.pref_bg_tiles_zone_other_source))
        }
        row.findViewById<TextView>(R.id.zone_details).text = lines.joinToString("\n")

        row.findViewById<Button>(R.id.zone_show).setOnClickListener { onShowZone(zone) }
        row.findViewById<Button>(R.id.zone_update).apply {
            // Its tiles come from the address they were downloaded from.
            isEnabled = !busy && zone.currentSource
            setOnClickListener { onUpdateZone(zone) }
        }
        row.findViewById<Button>(R.id.zone_delete).apply {
            isEnabled = !busy
            setOnClickListener { onDeleteZone(zone) }
        }
        return row
    }

    // Used space (scan of the store) and free space, off the UI thread.
    private fun refreshUsage() {
        ThreadPool.getWorker().execute {
            val usage = Framework.nativeGetBackgroundTilesOfflineUsage()
            UiThread.run {
                if (isAdded) {
                    offlineUsage.text = getString(
                        R.string.pref_bg_tiles_offline_usage,
                        Formatter.formatShortFileSize(requireContext(), usage[0]),
                        Formatter.formatShortFileSize(requireContext(), usage[1]),
                    )
                }
            }
        }
    }

    // Back to the map, framed on the zone.
    private fun onShowZone(zone: Zone) {
        applySettings()
        if (Framework.nativeShowBackgroundTilesZone(zone.id)) {
            requireActivity().finish()
        }
    }

    private fun onUpdateZone(zone: Zone) {
        if (isPrefetchRunning() || deleting) {
            showStatus(getString(R.string.pref_bg_tiles_zone_busy))
            return
        }
        // Same address and maximum zoom as shown here.
        applySettings()
        val message = if (zone.complete) {
            getString(R.string.pref_bg_tiles_zone_refresh_confirm, zone.tiles, zone.name)
        } else {
            getString(R.string.pref_bg_tiles_zone_complete_confirm, zone.tiles - zone.storedTiles, zone.name)
        }
        MaterialAlertDialogBuilder(requireActivity(), R.style.MwmTheme_AlertDialog)
            .setTitle(R.string.pref_bg_tiles_zone_update)
            .setMessage(message)
            .setPositiveButton(R.string.download) { _, _ ->
                if (Framework.nativeUpdateBackgroundTilesZone(zone.id)) {
                    startPolling()
                } else {
                    showStatus(getString(R.string.pref_bg_tiles_prefetch_unavailable))
                }
            }
            .setNegativeButton(R.string.cancel, null)
            .show()
    }

    private fun onDeleteZone(zone: Zone) {
        if (isPrefetchRunning() || deleting) {
            showStatus(getString(R.string.pref_bg_tiles_zone_busy))
            return
        }
        MaterialAlertDialogBuilder(requireActivity(), R.style.MwmTheme_AlertDialog)
            .setTitle(R.string.pref_bg_tiles_zone_delete)
            .setMessage(getString(R.string.pref_bg_tiles_zone_delete_confirm, zone.name))
            .setPositiveButton(R.string.pref_bg_tiles_zone_delete) { _, _ -> deleteZone(zone) }
            .setNegativeButton(R.string.cancel, null)
            .show()
    }

    // A large zone has many files: deleted on a worker thread, the rows disabled meanwhile.
    private fun deleteZone(zone: Zone) {
        deleting = true
        refreshZones()
        ThreadPool.getWorker().execute {
            val freed = Framework.nativeDeleteBackgroundTilesZone(zone.id)
            UiThread.run {
                deleting = false
                if (isAdded) {
                    showStatus(
                        if (freed < 0) {
                            getString(R.string.pref_bg_tiles_zone_busy)
                        } else {
                            getString(
                                R.string.pref_bg_tiles_zone_deleted,
                                zone.name,
                                Formatter.formatShortFileSize(requireContext(), freed),
                            )
                        },
                    )
                    refreshZones()
                }
            }
        }
    }

    private fun isPrefetchRunning(): Boolean =
        Framework.nativeGetBackgroundTilesPrefetchProgress()[0].toInt() == STATE_RUNNING

    // Updates the button label and the status line from the core; returns true while it runs.
    private fun refreshPrefetchStatus(): Boolean {
        if (!isAdded) {
            return false
        }
        // {state, total, done, failed, bytes}, see Framework.nativeGetBackgroundTilesPrefetchProgress.
        val progress = Framework.nativeGetBackgroundTilesPrefetchProgress()
        val state = progress[0].toInt()
        val total = progress[1]
        val done = progress[2]
        val failed = progress[3]
        val size = Formatter.formatShortFileSize(requireContext(), progress[4])

        val running = state == STATE_RUNNING
        prefetchButton.setText(
            if (running) R.string.pref_bg_tiles_prefetch_cancel else R.string.pref_bg_tiles_prefetch_start,
        )
        prefetchButton.isEnabled = running || enabledSwitch.isChecked

        val status = when (state) {
            STATE_RUNNING -> getString(R.string.pref_bg_tiles_prefetch_progress, done, total, size, failed)
            STATE_FINISHED -> getString(R.string.pref_bg_tiles_prefetch_done, done, size, failed)
            STATE_CANCELLED -> getString(R.string.pref_bg_tiles_prefetch_cancelled, done, total)
            STATE_STORAGE_FULL -> getString(R.string.pref_bg_tiles_prefetch_cache_full, done, total)
            else -> null
        }
        if (status != null) {
            showStatus(status)
        }
        return running
    }

    private fun showStatus(text: String) {
        prefetchStatus.text = text
        prefetchStatus.visibility = View.VISIBLE
    }

    private companion object {
        // RasterTileProvider::PrefetchState values returned by nativeGetBackgroundTilesPrefetchProgress.
        const val STATE_RUNNING = 1
        const val STATE_FINISHED = 2
        const val STATE_CANCELLED = 3
        const val STATE_STORAGE_FULL = 4

        // Same limit as RasterTileProvider::kMaxPrefetchTiles: larger areas are refused by the core.
        const val MAX_PREFETCH_TILES = 100_000L

        const val PROGRESS_POLL_MS = 500L
    }
}

private fun Slider.bindValueLabel(label: TextView) {
    addOnChangeListener { _, value, _ ->
        label.text = "${value.toInt()}"
    }
}
