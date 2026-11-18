/*
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */
package org.kde.kdeconnect.plugins.screenmirror

/** What the computer drags onto an app of the phone: some text, or a file (an image, usually) kept in the app's cache. */
object DragRequest {
    const val MAX_TEXT = 100_000
    const val MAX_FILE_BYTES = 50L * 1024 * 1024
    private const val MAX_LABEL = 14
    private const val MAX_NAME = 100
    private val MIME = Regex("[a-z0-9][a-z0-9!#$&^_.+-]*/[a-z0-9][a-z0-9!#$&^_.+-]*")
    private val SPACES = Regex("\\s+")

    /** The text to drag, cut to size; null when there is nothing to drag. */
    fun text(text: String?): String? = text?.takeIf { it.isNotBlank() }?.take(MAX_TEXT)

    /** A few characters for the drag shadow. */
    fun label(text: String): String = text.replace(SPACES, " ").trim().let { if (it.length > MAX_LABEL) it.take(MAX_LABEL - 1) + "…" else it }

    /** The packet's file name as a safe one for a file of our own: no directories, no control characters, not too long. */
    fun cleanName(name: String?): String {
        val clean = (name ?: "").substringAfterLast('/').substringAfterLast('\\').filter { it >= ' ' && it != '\u007f' }.trim().trimStart('.')
        if (clean.isEmpty()) return "file"
        if (clean.length <= MAX_NAME) return clean
        val extension = clean.substringAfterLast('.', "").takeIf { it.length in 1..10 }?.let { ".$it" } ?: ""
        return clean.take(MAX_NAME - extension.length) + extension
    }

    /** A concrete type such as image/png as the computer gave it, or null for anything else (no wildcards or parameters). */
    fun cleanMime(mime: String?): String? = mime?.trim()?.lowercase()?.takeIf { MIME.matches(it) && !it.endsWith("/*") }
}

/** The drag starts on the first touch only, and ends once: both the drop and a stray second touch can arrive twice. */
class DragFlow {
    private var started = false
    private var ended = false

    /** True for the touch-down that must start the drag. */
    fun onDown(): Boolean = (!started).also { started = true }

    /** True the first time the drag is over, and only if it ever started. */
    fun onEnded(): Boolean = (started && !ended).also { if (started) ended = true }
}
