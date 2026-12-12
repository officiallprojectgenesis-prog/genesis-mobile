package org.mtamobile.identity

import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import android.util.Base64
import org.json.JSONArray
import org.json.JSONObject
import java.security.KeyPairGenerator
import java.security.KeyStore
import java.security.Signature
import java.security.spec.ECGenParameterSpec
import java.util.UUID

/**
 * Call on a worker thread after the trusted Neon Identity issuer returns HTTP 428.
 *
 * Join-time key proof (Dryxio/san-andreas-online PR #135, Client/android/identity/README.md):
 * the ticket binds `cnf.jwk` to this attested key, so the key must stay until the join that
 * consumes the ticket has finished. [clear] deletes it.
 */
object AndroidTicketProof {
    private const val STORE = "AndroidKeyStore"
    @Volatile private var pendingAlias: String? = null

    fun create(challenge: String): JSONObject {
        require(challenge.matches(Regex("[A-Za-z0-9_-]{43}")))
        val nonce = Base64.decode(challenge, Base64.URL_SAFE or Base64.NO_PADDING or Base64.NO_WRAP)
        clear()
        val alias = "neon-ticket-" + UUID.randomUUID()
        val store = KeyStore.getInstance(STORE).apply { load(null) }
        val spec = KeyGenParameterSpec.Builder(alias, KeyProperties.PURPOSE_SIGN)
            .setAlgorithmParameterSpec(ECGenParameterSpec("secp256r1"))
            .setDigests(KeyProperties.DIGEST_SHA256)
            .setAttestationChallenge(nonce)
            .build()
        val generator = KeyPairGenerator.getInstance(KeyProperties.KEY_ALGORITHM_EC, STORE)
        generator.initialize(spec)
        val key = generator.generateKeyPair()
        val signature = Signature.getInstance("SHA256withECDSA").run {
            initSign(key.private)
            update("neon-android-ticket-v1\u0000".toByteArray(Charsets.US_ASCII))
            update(nonce)
            sign()
        }
        val chain = JSONArray()
        store.getCertificateChain(alias).forEach { chain.put(Base64.encodeToString(it.encoded, Base64.NO_WRAP)) }
        pendingAlias = alias
        return JSONObject().put("challenge", challenge).put("chain", chain)
            .put("signature", Base64.encodeToString(signature, Base64.NO_WRAP))
    }

    /** ASCII `jti` claim from a compact JWT ticket. */
    fun ticketId(ticket: String): String {
        val parts = ticket.split('.')
        require(parts.size == 3) { "invalid ticket" }
        val payload = String(
            Base64.decode(parts[1], Base64.URL_SAFE or Base64.NO_PADDING or Base64.NO_WRAP),
            Charsets.UTF_8
        )
        val jti = JSONObject(payload).optString("jti")
        require(jti.isNotEmpty() && jti.all { it.code in 33..126 }) { "invalid jti" }
        return jti
    }

    /**
     * DER ECDSA P-256/SHA-256 over `"neon-android-join-v1\0" || nonce || jti`
     * with the attested key kept from [create].
     */
    fun signJoin(nonce: ByteArray, ticketId: String): ByteArray {
        require(nonce.size == 32) { "join nonce must be 32 bytes" }
        require(ticketId.isNotEmpty() && ticketId.all { it.code in 33..126 }) { "invalid jti" }
        val alias = pendingAlias ?: error("no attested key for join proof")
        val store = KeyStore.getInstance(STORE).apply { load(null) }
        val entry = store.getEntry(alias, null) as? KeyStore.PrivateKeyEntry
            ?: error("attested key missing")
        return Signature.getInstance("SHA256withECDSA").run {
            initSign(entry.privateKey)
            update("neon-android-join-v1\u0000".toByteArray(Charsets.US_ASCII))
            update(nonce)
            update(ticketId.toByteArray(Charsets.US_ASCII))
            sign()
        }
    }

    fun clear() {
        val alias = pendingAlias
        pendingAlias = null
        if (alias == null) return
        try {
            KeyStore.getInstance(STORE).apply { load(null) }.deleteEntry(alias)
        } catch (_: Exception) {
        }
    }
}
