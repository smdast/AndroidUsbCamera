package local.usbcamera.sender

import android.annotation.SuppressLint
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.hardware.camera2.CameraCharacteristics
import android.hardware.display.DisplayManager
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.PowerManager
import android.util.Base64
import android.view.Display
import android.view.Surface
import java.security.SecureRandom
import java.util.Locale

internal data class SenderState(
    val message: Int = R.string.connect_usb,
    val error: String? = null,
    val code: String? = null,
    val address: String? = null,
    val confirm: Boolean = false,
    val active: Boolean = false,
    val remote: Boolean = false
)

internal class SenderService : Service() {
    private val main = Handler(Looper.getMainLooper())
    private var session: SenderSession? = null
    private var wakeLock: PowerManager.WakeLock? = null
    @Volatile private var displayRotation = Surface.ROTATION_0
    private val displays by lazy { getSystemService(DisplayManager::class.java) }
    private val displayListener = object : DisplayManager.DisplayListener {
        override fun onDisplayAdded(displayId: Int) = Unit
        override fun onDisplayRemoved(displayId: Int) = Unit
        override fun onDisplayChanged(displayId: Int) {
            if (displayId == Display.DEFAULT_DISPLAY) readDisplayRotation()
        }
    }

    override fun onCreate() {
        super.onCreate()
        displays.registerDisplayListener(displayListener, main)
        readDisplayRotation()
    }

    private fun readDisplayRotation() {
        val display = displays.getDisplay(Display.DEFAULT_DISPLAY) ?: return
        // The lock screen may switch to portrait as it turns off.
        if (display.state == Display.STATE_ON) displayRotation = display.rotation
    }

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_STOP) {
            end(SenderState(R.string.stopped))
            return START_NOT_STICKY
        }
        if (intent?.action != ACTION_START) {
            stopSelf()
            return START_NOT_STICKY
        }
        if (session != null) return START_NOT_STICKY
        val remote = intent.getBooleanExtra("remote", false)
        val token = storedToken(this)
        val link = selectedLink(this)
        selectLink(this, link)
        val code = if (token == null && link == Link.ADB) String.format(Locale.ROOT, "%08d", SecureRandom().nextInt(100_000_000)) else null
        try {
            val waitingNotification = notification(if (remote) R.string.notification_remote else R.string.notification_waiting)
            if (Build.VERSION.SDK_INT >= 30) {
                val mic = checkSelfPermission(android.Manifest.permission.RECORD_AUDIO) ==
                    android.content.pm.PackageManager.PERMISSION_GRANTED
                startForeground(NOTIFICATION_ID, waitingNotification, ServiceInfo.FOREGROUND_SERVICE_TYPE_CAMERA or
                    (if (mic) ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE else 0))
            } else {
                startForeground(NOTIFICATION_ID, waitingNotification)
            }
        } catch (_: SecurityException) {
            end(SenderState(R.string.foreground_unavailable))
            return START_NOT_STICKY
        }
        if (remote && (token == null || !canShowRemoteNotice())) {
            val reason = if (token == null) R.string.remote_needs_pairing else R.string.remote_needs_notifications
            end(SenderState(reason))
            return START_NOT_STICKY
        }

        val lens = intent.getIntExtra("lens", CameraCharacteristics.LENS_FACING_FRONT)
        listen(lens, remote, code, token, link)
        return START_NOT_STICKY
    }

    @SuppressLint("WakelockTimeout")
    private fun holdCpu() {
        if (wakeLock == null) {
            wakeLock = getSystemService(PowerManager::class.java)
                .newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "$packageName:usb-stream")
                .apply { setReferenceCounted(false); acquire() }
        }
    }

    private fun canShowRemoteNotice(): Boolean {
        val manager = getSystemService(NotificationManager::class.java)
        return manager.areNotificationsEnabled() &&
            manager.getNotificationChannel(CHANNEL)?.importance != NotificationManager.IMPORTANCE_NONE
    }

    private fun listen(lens: Int, remote: Boolean, code: String?, token: ByteArray?, link: Link) {
        val waiting = SenderState(
            message = when {
                remote -> R.string.remote_ready
                link != Link.ADB && token == null -> R.string.waiting_network
                code == null -> R.string.waiting_for_pc
                else -> R.string.waiting_for_code
            },
            address = localAddress(link)?.ip?.hostAddress, code = code, active = true, remote = remote
        )
        val sender = SenderSession(applicationContext, lens, { displayRotation }, link, { owner, digits ->
            main.post {
                if (session === owner && !owner.approval.isDone) {
                    pending = owner.approval
                    publish(waiting.copy(message = R.string.confirm_network, code = digits, confirm = true))
                }
            }
        }, code, token, remote,
            { !remote || canShowRemoteNotice() }, { newToken ->
            preferences(this).edit().putString(TOKEN_KEY, Base64.encodeToString(newToken, Base64.NO_WRAP)).commit()
        }) { owner, message, finished ->
            main.post {
                if (session !== owner) return@post
                if (!finished) {
                    if (remote && !canShowRemoteNotice()) {
                        end(SenderState(R.string.remote_needs_notifications))
                        return@post
                    }
                    holdCpu()
                    publish(SenderState(if (message == "video") R.string.video_only else R.string.streaming, active = true, remote = remote))
                    updateNotification(if (message == "video") R.string.video_only else R.string.notification_streaming)
                } else if (remote && owner.canListenAgain && canShowRemoteNotice()) {
                    releaseCpu()
                    publish(waiting)
                    updateNotification(R.string.notification_remote)
                    main.postDelayed({
                        if (session === owner) listen(lens, true, null, token, link)
                    }, 350)
                } else {
                    end(SenderState(error = message))
                }
            }
        }
        session = sender
        if (!remote) holdCpu()
        publish(waiting)
        sender.start()
    }

    private fun updateNotification(message: Int) {
        getSystemService(NotificationManager::class.java).notify(NOTIFICATION_ID, notification(message))
    }

    private fun notification(message: Int): Notification {
        val manager = getSystemService(NotificationManager::class.java)
        manager.createNotificationChannel(NotificationChannel(
            CHANNEL, getString(R.string.notification_channel), NotificationManager.IMPORTANCE_LOW
        ))
        val immutable = PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
        val open = PendingIntent.getActivity(this, 0,
            Intent(this, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP), immutable)
        val stop = PendingIntent.getService(this, 1, Intent(this, SenderService::class.java).setAction(ACTION_STOP), immutable)
        return Notification.Builder(this, CHANNEL)
            .setSmallIcon(R.drawable.ic_camera)
            .setContentTitle(getString(R.string.app_name))
            .setContentText(getString(message))
            .setVisibility(Notification.VISIBILITY_PUBLIC)
            .setContentIntent(open)
            .addAction(Notification.Action.Builder(null, getString(R.string.stop), stop).build())
            .setOngoing(true)
            .build()
    }

    private fun release() {
        pending = null
        session?.close()
        session = null
        releaseCpu()
    }

    private fun releaseCpu() {
        wakeLock?.let { if (it.isHeld) it.release() }
        wakeLock = null
    }

    private fun end(state: SenderState) {
        release()
        stopForeground(STOP_FOREGROUND_REMOVE)
        publish(state)
        stopSelf()
    }

    override fun onDestroy() {
        displays.unregisterDisplayListener(displayListener)
        release()
        if (state.active) publish(SenderState(R.string.stopped))
        super.onDestroy()
    }

    companion object {
        const val ACTION_START = "local.usbcamera.sender.START"
        const val ACTION_STOP = "local.usbcamera.sender.STOP"
        private const val TOKEN_KEY = "pc_token"
        private const val CHANNEL = "usb_stream"
        private const val NOTIFICATION_ID = 1
        var state = SenderState()
            private set
        var observer: ((SenderState) -> Unit)? = null

        private fun publish(next: SenderState) {
            state = next
            observer?.invoke(next)
        }

        private fun preferences(context: Context) = context.getSharedPreferences("usb_pairing", Context.MODE_PRIVATE)

        private fun storedToken(context: Context): ByteArray? =
            preferences(context).getString(TOKEN_KEY, null)?.let { value ->
                runCatching { Base64.decode(value, Base64.NO_WRAP) }.getOrNull()?.takeIf { it.size == 32 }
            }

        private var pending: java.util.concurrent.CompletableFuture<Boolean>? = null

        fun approve(displayed: SenderState) {
            if (displayed === state && state.confirm) pending?.complete(true)
        }

        fun selectedLink(context: Context): Link {
            val saved = preferences(context).getString("link", null)
            return Link.entries.find { it.name == saved } ?: if (paired(context)) Link.ADB else Link.WIFI
        }

        fun selectLink(context: Context, link: Link) {
            if (!state.active) preferences(context).edit().putString("link", link.name).apply()
        }

        fun paired(context: Context): Boolean = storedToken(context) != null

        fun forget(context: Context) {
            if (!state.active) {
                val removed = preferences(context).edit().remove(TOKEN_KEY).commit()
                publish(SenderState(if (removed) R.string.pairing_removed else R.string.pairing_save_failed))
            }
        }
    }
}
