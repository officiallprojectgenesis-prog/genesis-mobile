package com.saonline.neonlauncher.ui

/**
 * Nickname checks and Georgian-to-ASCII transliteration for mobile join packets
 * (NEON_MAX_PLAYER_NICK_LENGTH = 22, ASCII 33..126, no backtick).
 */
object NicknameRules {
    const val MAX_LENGTH = 22

    private val KA_TO_LATIN = mapOf(
        'ა' to "a", 'ბ' to "b", 'გ' to "g", 'დ' to "d", 'ე' to "e", 'ვ' to "v",
        'ზ' to "z", 'თ' to "t", 'ი' to "i", 'კ' to "k", 'ლ' to "l", 'მ' to "m",
        'ნ' to "n", 'ო' to "o", 'პ' to "p", 'ჟ' to "zh", 'რ' to "r", 'ს' to "s",
        'ტ' to "t", 'უ' to "u", 'ფ' to "p", 'ქ' to "k", 'ღ' to "gh", 'ყ' to "q",
        'შ' to "sh", 'ჩ' to "ch", 'ც' to "ts", 'ძ' to "dz", 'წ' to "ts", 'ჭ' to "ch",
        'ხ' to "kh", 'ჯ' to "j", 'ჰ' to "h"
    )

    enum class Result { OK, EMPTY, INVALID, RESERVED }

    fun toAsciiTransportNick(raw: String): String {
        val out = StringBuilder()
        for (ch in raw.trim()) {
            val mapped = KA_TO_LATIN[ch]
            when {
                mapped != null -> out.append(mapped)
                ch.isWhitespace() -> out.append('.')
                ch.code in 33..126 && ch != '`' -> out.append(ch)
            }
        }
        return out.toString().take(MAX_LENGTH)
    }

    fun check(nick: String): Result {
        val normalized = toAsciiTransportNick(nick)
        if (normalized.isEmpty()) return Result.EMPTY
        if (normalized.length > MAX_LENGTH || normalized.any { it.code < 33 || it.code > 126 }) return Result.INVALID
        val lower = normalized.lowercase()
        if (lower == "admin" || lower == "console" || lower == "server" || '`' in normalized) return Result.RESERVED
        return Result.OK
    }
}
