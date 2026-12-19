package local.usbcamera.sender

import android.os.Build
import android.os.SystemClock
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import java.io.Closeable
import java.io.DataInputStream
import java.io.IOException
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.Inet4Address
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.NetworkInterface
import java.net.ServerSocket
import java.nio.ByteBuffer
import java.security.KeyPairGenerator
import java.security.KeyStore
import java.security.MessageDigest
import java.security.SecureRandom
import java.security.spec.ECGenParameterSpec
import java.util.Locale
import javax.crypto.Mac
import javax.crypto.spec.SecretKeySpec
import javax.net.ssl.KeyManagerFactory
import javax.net.ssl.SSLContext
import javax.net.ssl.SSLSocket
import kotlin.concurrent.thread

internal enum class Link { WIFI, TETHER, ADB }

internal data class LocalAddress(val ip: Inet4Address, val prefix: Int) {
    fun accepts(peer: InetAddress): Boolean {
        if (peer !is Inet4Address || peer == ip || prefix !in 1..30) return false
        val diff = ByteBuffer.wrap(peer.address).int xor ByteBuffer.wrap(ip.address).int
        return (diff ushr (32 - prefix)) == 0
    }
}

internal fun localAddress(link: Link): LocalAddress? = runCatching {
    val names = when (link) {
        Link.WIFI -> Regex("(wlan|wifi)[0-9]+")
        Link.TETHER -> Regex("(rndis|usb|ncm|tether)[0-9]+")
        Link.ADB -> return null
    }
    NetworkInterface.getNetworkInterfaces().toList().filter { names.matches(it.name) }
        .flatMap { it.interfaceAddresses }.firstNotNullOfOrNull {
            val ip = it.address as? Inet4Address ?: return@firstNotNullOfOrNull null
            if (ip.isSiteLocalAddress && it.networkPrefixLength in 1..30)
                LocalAddress(ip, it.networkPrefixLength.toInt()) else null
        }
}.getOrNull()

private fun digest(vararg items: ByteArray) = MessageDigest.getInstance("SHA-256").apply {
    items.forEach { update(it) }
}.digest()

private fun proof(token: ByteArray, data: ByteArray) = Mac.getInstance("HmacSHA256").apply {
    init(SecretKeySpec(token, "HmacSHA256"))
}.doFinal(data)

// Only one selected local IPv4 interface serves TLS. No port forwarding or cloud service.
internal class LocalLink(val address: LocalAddress, private val link: Link) {
    private val random = SecureRandom()
    private val tls = SSLContext.getInstance("TLS")
    private val fingerprint: ByteArray

    init {
        val store = KeyStore.getInstance("AndroidKeyStore").apply { load(null) }
        val alias = "camera-local-tls"
        // Conscrypt supplies an already hashed transcript to AndroidKeyStore.
        if (store.containsAlias(alias)) {
            val key = store.getKey(alias, null)
            val info = java.security.KeyFactory.getInstance(key.algorithm, "AndroidKeyStore")
                .getKeySpec(key, android.security.keystore.KeyInfo::class.java)
            if (KeyProperties.DIGEST_NONE !in info.digests) store.deleteEntry(alias)
        }
        if (!store.containsAlias(alias)) {
            KeyPairGenerator.getInstance(KeyProperties.KEY_ALGORITHM_EC, "AndroidKeyStore").apply {
                initialize(KeyGenParameterSpec.Builder(alias, KeyProperties.PURPOSE_SIGN or KeyProperties.PURPOSE_VERIFY)
                    .setAlgorithmParameterSpec(ECGenParameterSpec("secp256r1"))
                    .setDigests(KeyProperties.DIGEST_SHA256, KeyProperties.DIGEST_NONE).build())
                generateKeyPair()
            }
        }
        val keys = KeyManagerFactory.getInstance(KeyManagerFactory.getDefaultAlgorithm())
        keys.init(store, null)
        fingerprint = digest(store.getCertificate(alias).encoded)
        tls.init(keys.keyManagers, null, random)
    }

    fun discovery(token: ByteArray?): Closeable {
        val udp = DatagramSocket(37172)
        thread(name = "camera-discovery") {
            val bytes = ByteArray(128)
            val label = Build.MODEL.filter { it.isLetterOrDigit() || it in " -_." }.take(32).toByteArray()
            val magic = "UC09".toByteArray()
            while (!udp.isClosed) {
                try {
                    val packet = DatagramPacket(bytes, bytes.size)
                    udp.receive(packet)
                    if (packet.length != 36 || !address.accepts(packet.address) ||
                        !bytes.copyOfRange(0, 4).contentEquals(magic)) continue
                    val query = bytes.copyOf(36)
                    val flags = (if (token == null) 0 else 1) + (if (link == Link.TETHER) 2 else 0)
                    val id = if (token == null) fingerprint else proof(token, query)
                    val reply = query + flags.toByte() + id + label
                    udp.send(DatagramPacket(reply, reply.size, packet.address, packet.port))
                } catch (_: IOException) { break }
            }
        }
        return udp
    }

    fun listener(port: Int): ServerSocket = tls.serverSocketFactory.createServerSocket().apply {
        reuseAddress = true
        bind(InetSocketAddress(address.ip, port), 4)
    }

    fun accept(listener: ServerSocket, deadline: Long?, token: ByteArray?, audio: Boolean,
               track: (SSLSocket) -> Unit, confirm: (String) -> Boolean): SSLSocket {
        repeat(5) {
            val left = deadline?.minus(SystemClock.elapsedRealtime())
            if (left != null && left <= 0) throw IOException("接続待ちの時間が過ぎました。")
            listener.soTimeout = left?.toInt() ?: 0
            val socket = listener.accept() as SSLSocket
            track(socket)
            var prompted = false
            try {
                if (!address.accepts(socket.inetAddress)) throw IOException()
                socket.soTimeout = 3500
                socket.tcpNoDelay = true
                socket.enabledProtocols = arrayOf("TLSv1.2")
                socket.enabledCipherSuites = arrayOf("TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256")
                socket.startHandshake()
                val input = DataInputStream(socket.inputStream)
                val output = socket.outputStream
                if (input.readInt() != 0x55434c39) throw IOException()
                val role = input.readUnsignedByte()
                if (role != (if (audio) 3 else if (token == null) 1 else 2)) throw IOException()
                val nonce = ByteArray(32).also(random::nextBytes)
                if (token == null) {
                    // Commit before revealing the phone nonce. Compare only on trusted screens.
                    val commitment = ByteArray(32).also(input::readFully)
                    output.write(nonce)
                    val client = ByteArray(32).also(input::readFully)
                    if (!MessageDigest.isEqual(commitment, digest(client))) throw IOException()
                    val value = ByteBuffer.wrap(digest(fingerprint, client, nonce)).int.toLong() and 0xffffffffL
                    prompted = true
                    if (!confirm(String.format(Locale.ROOT, "%08d", value % 100_000_000))) {
                        socket.close()
                        throw java.util.concurrent.CancellationException("登録を中止しました。")
                    }
                } else {
                    val client = ByteArray(32).also(input::readFully)
                    output.write(proof(token, digest(byteArrayOf((role + 16).toByte()), fingerprint, client)))
                    output.write(nonce)
                    val supplied = ByteArray(32).also(input::readFully)
                    val expected = proof(token, digest(byteArrayOf(role.toByte()), fingerprint, nonce))
                    if (!MessageDigest.isEqual(supplied, expected)) throw IOException()
                }
                output.write(1)
                return socket
            } catch (_: IOException) {
                runCatching { socket.close() }
                if (prompted) throw IOException("接続が切れました。もう一度登録してください。")
            }
        }
        throw IOException("PCの登録と接続方法を確認してください。")
    }
}
