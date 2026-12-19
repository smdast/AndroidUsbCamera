package local.usbcamera.sender

import android.Manifest
import android.app.Activity
import android.content.Intent
import android.content.pm.PackageManager
import android.content.res.ColorStateList
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.RippleDrawable
import android.hardware.camera2.CameraCharacteristics
import android.os.Build
import android.os.Bundle
import android.view.View
import android.view.ViewGroup.LayoutParams.MATCH_PARENT
import android.view.WindowInsets
import android.widget.Button
import android.widget.LinearLayout
import android.widget.RadioButton
import android.widget.RadioGroup
import android.widget.TextView
import kotlin.math.roundToInt

class MainActivity : Activity() {
    private lateinit var statusHeading: TextView
    private lateinit var statusDetails: TextView
    private lateinit var indicator: View
    private lateinit var codePanel: View
    private lateinit var codeDigits: TextView
    private lateinit var streamAction: Button
    private lateinit var remoteAction: Button
    private lateinit var links: RadioGroup
    private lateinit var settings: Button
    private lateinit var approve: Button
    private lateinit var cameras: RadioGroup
    private lateinit var front: RadioButton
    private lateinit var back: RadioButton
    private lateinit var pairingFooter: View
    private lateinit var pairingHint: TextView
    private lateinit var forgetButton: Button
    private var localNotice: Int? = null
    private var pendingRemote = false
    private val permissions = arrayOf(Manifest.permission.CAMERA, Manifest.permission.RECORD_AUDIO)

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_main)
        configureLayout()
        statusHeading = findViewById(R.id.status_heading)
        statusDetails = findViewById(R.id.status_details)
        indicator = findViewById(R.id.indicator)
        codePanel = findViewById(R.id.pairing_code)
        codeDigits = findViewById(R.id.code_digits)
        streamAction = findViewById(R.id.stream_action)
        remoteAction = findViewById(R.id.remote_action)
        cameras = findViewById(R.id.cameras)
        front = findViewById(R.id.front_camera)
        back = findViewById(R.id.rear_camera)
        pairingFooter = findViewById(R.id.pairing_footer)
        pairingHint = findViewById(R.id.pairing_hint)
        forgetButton = findViewById(R.id.forget_pc)

        links = findViewById(R.id.links)
        settings = findViewById(R.id.open_settings)
        approve = findViewById(R.id.approve)
        links.check(when (SenderService.selectedLink(this)) {
            Link.ADB -> R.id.adb
            Link.TETHER -> R.id.tether
            Link.WIFI -> R.id.wifi
        })
        links.setOnCheckedChangeListener { _, id ->
            SenderService.selectLink(this, when (id) {
                R.id.adb -> Link.ADB
                R.id.tether -> Link.TETHER
                else -> Link.WIFI
            })
            showNotice(R.string.connect_usb)
        }
        settings.setOnClickListener {
            val action = if (SenderService.selectedLink(this) == Link.WIFI)
                android.provider.Settings.ACTION_WIFI_SETTINGS else android.provider.Settings.ACTION_WIRELESS_SETTINGS
            runCatching { startActivity(Intent(action)) }.onFailure {
                startActivity(Intent(android.provider.Settings.ACTION_SETTINGS))
            }
        }
        pendingRemote = savedInstanceState?.getBoolean("remote") ?: false
        streamAction.setOnClickListener {
            if (SenderService.state.active) {
                startService(Intent(this, SenderService::class.java).setAction(SenderService.ACTION_STOP))
            } else {
                requestStart(remote = false)
            }
        }
        forgetButton.setOnClickListener { SenderService.forget(this) }
        remoteAction.setOnClickListener { requestStart(remote = true) }
    }

    @Suppress("DEPRECATION")
    private fun configureLayout() {
        val config = resources.configuration
        val wide = config.screenWidthDp >= 600 && config.fontScale < 1.35f
        val page = findViewById<View>(R.id.page)
        if (config.screenWidthDp >= 960) page.layoutParams.width = dp(900)
        if (wide) {
            findViewById<LinearLayout>(R.id.panels).orientation = LinearLayout.HORIZONTAL
            findViewById<View>(R.id.controls).layoutParams = LinearLayout.LayoutParams(0, MATCH_PARENT, 1f)
            findViewById<View>(R.id.connection).layoutParams = LinearLayout.LayoutParams(0, MATCH_PARENT, 1f).apply {
                marginStart = dp(16)
            }
        }
        if (Build.VERSION.SDK_INT >= 30) {
            window.setDecorFitsSystemWindows(false)
        } else {
            window.decorView.systemUiVisibility = View.SYSTEM_UI_FLAG_LAYOUT_STABLE or
                View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN or View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION or
                View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR or View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR
        }
        val viewport = findViewById<View>(R.id.viewport)
        val horizontalPadding = dp(if (wide) 26 else 18)
        val verticalPadding = dp(if (wide) 14 else 18)
        viewport.setOnApplyWindowInsetsListener { view, insets ->
            if (Build.VERSION.SDK_INT >= 30) {
                val safe = insets.getInsets(WindowInsets.Type.systemBars() or WindowInsets.Type.displayCutout())
                view.setPadding(horizontalPadding + safe.left, verticalPadding + safe.top,
                    horizontalPadding + safe.right, verticalPadding + safe.bottom)
            } else {
                view.setPadding(horizontalPadding + insets.systemWindowInsetLeft,
                    verticalPadding + insets.systemWindowInsetTop,
                    horizontalPadding + insets.systemWindowInsetRight, verticalPadding + insets.systemWindowInsetBottom)
            }
            insets
        }
        viewport.requestApplyInsets()
    }

    override fun onSaveInstanceState(outState: Bundle) {
        outState.putBoolean("remote", pendingRemote)
        super.onSaveInstanceState(outState)
    }

    private fun requestStart(remote: Boolean) {
        val link = SenderService.selectedLink(this)
        if (link != Link.ADB && localAddress(link) == null) {
            showNotice(if (link == Link.WIFI) R.string.wifi_missing else R.string.tether_hint)
            return
        }
        pendingRemote = remote
        if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED ||
            (checkSelfPermission(Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED &&
                !getPreferences(MODE_PRIVATE).getBoolean("asked_mic", false))) {
            getPreferences(MODE_PRIVATE).edit().putBoolean("asked_mic", true).apply()
            requestPermissions(permissions, 1)
            return
        }
        if (Build.VERSION.SDK_INT >= 33 &&
            checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED &&
            !getPreferences(MODE_PRIVATE).getBoolean("asked_notifications", false)
        ) {
            getPreferences(MODE_PRIVATE).edit().putBoolean("asked_notifications", true).apply()
            requestPermissions(arrayOf(Manifest.permission.POST_NOTIFICATIONS), 2)
            return
        }
        start(remote)
    }

    override fun onRequestPermissionsResult(requestCode: Int, names: Array<out String>, results: IntArray) {
        super.onRequestPermissionsResult(requestCode, names, results)
        if (requestCode == 2) {
            start(pendingRemote)
        } else if (requestCode == 1) {
            if (results.isNotEmpty() && checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED)
                requestStart(pendingRemote)
            else showNotice(R.string.permissions_denied)
        }
    }

    private fun start(remote: Boolean) {
        if (SenderService.state.active) return
        val lens = if (cameras.checkedRadioButtonId == front.id) {
            CameraCharacteristics.LENS_FACING_FRONT
        } else {
            CameraCharacteristics.LENS_FACING_BACK
        }
        try {
            startForegroundService(Intent(this, SenderService::class.java)
                .setAction(SenderService.ACTION_START)
                .putExtra("remote", remote)
                .putExtra("lens", lens))
        } catch (_: IllegalStateException) {
            showNotice(R.string.foreground_unavailable)
        } catch (_: SecurityException) {
            showNotice(R.string.foreground_unavailable)
        }
    }

    private fun showNotice(message: Int) {
        localNotice = message
        render(SenderService.state)
    }

    private fun render(state: SenderState) {
        val live = state.message == R.string.streaming || state.message == R.string.video_only
        val (heading, color) = when {
            live -> R.string.status_streaming to R.color.screen_indicator_live
            state.remote -> R.string.remote_heading to R.color.screen_indicator_wait
            state.active -> R.string.status_waiting to R.color.screen_indicator_wait
            else -> R.string.status_idle to R.color.screen_indicator_idle
        }
        statusHeading.setText(heading)
        indicator.background = GradientDrawable().apply {
            shape = GradientDrawable.OVAL
            setColor(getColor(color))
        }
        val link = SenderService.selectedLink(this)
        for (i in 0 until links.childCount) links.getChildAt(i).isEnabled = !state.active
        settings.visibility = if (!state.active && link != Link.ADB) View.VISIBLE else View.GONE
        val hint = when (link) {
            Link.WIFI -> R.string.wifi_hint
            Link.TETHER -> R.string.tether_hint
            Link.ADB -> R.string.adb_hint
        }
        val message = localNotice ?: state.message
        val description = if (localNotice == null && state.error != null) state.error
            else getString(if (message == R.string.connect_usb) hint else message)
        statusDetails.text = state.address?.let { getString(R.string.address_hint, description, it) } ?: description
        approve.visibility = if (state.confirm) View.VISIBLE else View.GONE
        approve.setOnClickListener { SenderService.approve(state) }
        codePanel.visibility = if (state.code == null) View.GONE else View.VISIBLE
        codeDigits.text = state.code.orEmpty()
        codeDigits.contentDescription = state.code?.toList()?.joinToString(" ")

        streamAction.setText(when {
            state.remote && live -> R.string.remote_stop_all
            state.remote -> R.string.remote_stop_wait
            live -> R.string.stop_stream
            state.active -> R.string.cancel_wait
            else -> R.string.start_stream
        })
        val actionFill = GradientDrawable().apply {
            cornerRadius = dp(13).toFloat()
            setColor(getColor(if (state.active) R.color.screen_stop else R.color.screen_brand))
        }
        streamAction.background = RippleDrawable(
            ColorStateList.valueOf(getColor(R.color.screen_press_on_color)), actionFill, null
        )
        front.isEnabled = !state.active
        back.isEnabled = !state.active
        cameras.alpha = if (state.active) 0.58f else 1f

        val paired = SenderService.paired(this)
        pairingFooter.visibility = if (state.active) View.GONE else View.VISIBLE
        pairingHint.setText(if (paired) R.string.paired_hint else
            if (link == Link.ADB) R.string.unpaired_hint else R.string.network_hint)
        forgetButton.visibility = if (paired && !state.active) View.VISIBLE else View.GONE
        remoteAction.visibility = if (paired && !state.active) View.VISIBLE else View.GONE
    }

    private fun dp(value: Int) = (value * resources.displayMetrics.density).roundToInt()

    override fun onStart() {
        super.onStart()
        SenderService.observer = { state ->
            localNotice = null
            render(state)
        }
        render(SenderService.state)
    }

    override fun onStop() {
        SenderService.observer = null
        super.onStop()
    }
}
