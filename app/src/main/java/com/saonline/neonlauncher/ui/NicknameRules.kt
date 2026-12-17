package com.saonline.neonlauncher.ui

/**
 * Nickname checks and Georgian-to-ASCII transliteration for mobile join packets
 * (NEON_MAX_PLAYER_NICK_LENGTH = 22, ASCII 33..126, no backtick),
 * enforcing Roleplay format: Name.Surname / სახელი.გვარი.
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

    private val EN_RP_REGEX = Regex("^[A-Za-z]{2,}\\.[A-Za-z]{2,}$")
    private val KA_RP_REGEX = Regex("^[\u10D0-\u10F0]{2,}\\.[\u10D0-\u10F0]{2,}$")

    enum class Result { OK, EMPTY, INVALID_FORMAT, TOO_LONG, RESERVED }

    fun normalizeDisplay(raw: String): String {
        val cleaned = raw.trim().replace(Regex("\\s+"), ".").replace("`", "")
        if (EN_RP_REGEX.matches(cleaned)) {
            val parts = cleaned.split('.')
            return parts[0].lowercase().replaceFirstChar { it.uppercaseChar() } + "." +
                parts[1].lowercase().replaceFirstChar { it.uppercaseChar() }
        }
        return cleaned
    }

    fun toAsciiTransportNick(raw: String): String {
        val normalized = normalizeDisplay(raw)
        val out = StringBuilder()
        for (ch in normalized) {
            val mapped = KA_TO_LATIN[ch]
            when {
                mapped != null -> out.append(mapped)
                ch.code in 33..126 && ch != '`' -> out.append(ch)
            }
        }
        return out.toString().take(MAX_LENGTH)
    }

    fun check(raw: String): Result {
        val display = normalizeDisplay(raw)
        if (display.isEmpty()) return Result.EMPTY
        if (!EN_RP_REGEX.matches(display) && !KA_RP_REGEX.matches(display)) {
            return Result.INVALID_FORMAT
        }
        if (display.toByteArray(Charsets.UTF_8).size > 64) {
            return Result.TOO_LONG
        }
        val ascii = toAsciiTransportNick(display)
        if (ascii.length < 3 || ascii.length > MAX_LENGTH || ascii.any { it.code < 33 || it.code > 126 }) {
            return Result.INVALID_FORMAT
        }
        val lower = ascii.lowercase()
        if (lower == "admin" || lower == "console" || lower == "server" || '`' in display) {
            return Result.RESERVED
        }
        return Result.OK
    }
}
