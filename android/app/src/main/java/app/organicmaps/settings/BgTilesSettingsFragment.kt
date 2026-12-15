package app.organicmaps.settings

import android.os.Bundle
import android.text.format.Formatter
import android.view.LayoutInflater
import android.view.View
import android.view.ViewGroup
import android.widget.Button
import android.widget.TextView
import androidx.appcompat.widget.SwitchCompat
import androidx.core.view.ViewCompat
import androidx.core.widget.doAfterTextChanged
import app.organicmaps.R
import app.organicmaps.base.BaseMwmFragment
import app.organicmaps.sdk.Framework
import app.organicmaps.util.WindowInsetUtils.ScrollableContentInsetsListener
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import com.google.android.material.slider.Slider
import com.google.android.material.textfield.TextInputEditText
import com.google.android.material.textfield.TextInputLayout

// Settings sub-screen for the custom raster background tiles (XYZ {z}/{x}/{y} source).
// Values are persisted in the C++ core (not SharedPreferences); the layer is rendered when the
// "enabled" switch is on. Edits are applied together in onPause() when the user leaves the screen,
// or right before an offline download, which uses the values shown here.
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
            if (refreshPrefetchStatus()) {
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

    // Start (after a confirmation showing the tile count) or cancel the offline download.
    private fun onPrefetchClicked() {
        if (isPrefetchRunning()) {
            Framework.nativeCancelBackgroundTilesPrefetch()
            refreshPrefetchStatus()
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

        MaterialAlertDialogBuilder(requireActivity(), R.style.MwmTheme_AlertDialog)
            .setTitle(R.string.pref_bg_tiles_prefetch_start)
            .setMessage(getString(R.string.pref_bg_tiles_prefetch_confirm, tileCount, maxZoomSlider.value.toInt()))
            .setPositiveButton(R.string.download) { _, _ -> startPrefetch() }
            .setNegativeButton(R.string.cancel, null)
            .show()
    }

    private fun startPrefetch() {
        if (!Framework.nativeStartBackgroundTilesPrefetch()) {
            showStatus(getString(R.string.pref_bg_tiles_prefetch_unavailable))
            return
        }
        view?.removeCallbacks(progressPoller)
        view?.post(progressPoller)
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
            STATE_CACHE_FULL -> getString(R.string.pref_bg_tiles_prefetch_cache_full, done, total)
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
        const val STATE_CACHE_FULL = 4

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
