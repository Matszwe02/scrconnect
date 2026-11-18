/*
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */
package org.kde.kdeconnect.plugins.screenmirror

import org.junit.Assert
import org.junit.Test

class DragRequestTest {
    @Test
    fun blankTextIsNothingToDrag() {
        Assert.assertNull(DragRequest.text(null))
        Assert.assertNull(DragRequest.text("  \n"))
        Assert.assertEquals("hi", DragRequest.text("hi"))
    }

    @Test
    fun hugeTextIsCut() {
        Assert.assertEquals(DragRequest.MAX_TEXT, DragRequest.text("a".repeat(DragRequest.MAX_TEXT + 5))!!.length)
    }

    @Test
    fun labelsAreShort() {
        Assert.assertEquals("a b", DragRequest.label(" a \n b "))
        Assert.assertEquals("photo.png", DragRequest.label("photo.png"))
        val label = DragRequest.label("x".repeat(100))
        Assert.assertEquals(14, label.length)
        Assert.assertTrue(label.endsWith("…"))
    }

    @Test
    fun fileNamesStayInsideTheirFolder() {
        Assert.assertEquals("passwd", DragRequest.cleanName("../../etc/passwd"))
        Assert.assertEquals("evil.png", DragRequest.cleanName("C:\\Users\\me\\evil.png"))
        Assert.assertEquals("hidden", DragRequest.cleanName(".hidden"))
        Assert.assertEquals("ab.txt", DragRequest.cleanName("a\u0000b\n.txt"))
        Assert.assertEquals("file", DragRequest.cleanName(null))
        Assert.assertEquals("file", DragRequest.cleanName("  / "))
        Assert.assertEquals("with space.jpg", DragRequest.cleanName("with space.jpg"))
    }

    @Test
    fun longFileNamesKeepTheirExtension() {
        val name = DragRequest.cleanName("n".repeat(300) + ".jpeg")
        Assert.assertEquals(100, name.length)
        Assert.assertTrue(name.endsWith(".jpeg"))
    }

    @Test
    fun onlyConcreteMimeTypesPass() {
        Assert.assertEquals("image/png", DragRequest.cleanMime(" Image/PNG "))
        Assert.assertEquals("application/vnd.android.package-archive", DragRequest.cleanMime("application/vnd.android.package-archive"))
        Assert.assertEquals("image/svg+xml", DragRequest.cleanMime("image/svg+xml"))
        Assert.assertNull(DragRequest.cleanMime("image/*"))
        Assert.assertNull(DragRequest.cleanMime("*/*"))
        Assert.assertNull(DragRequest.cleanMime("text/plain; charset=utf-8"))
        Assert.assertNull(DragRequest.cleanMime("png"))
        Assert.assertNull(DragRequest.cleanMime(""))
        Assert.assertNull(DragRequest.cleanMime(null))
    }

    @Test
    fun theDragStartsOnTheFirstTouchOnly() {
        val flow = DragFlow()
        Assert.assertTrue(flow.onDown())
        Assert.assertFalse(flow.onDown())
    }

    @Test
    fun theDragEndsOnceAndOnlyAfterStarting() {
        val flow = DragFlow()
        Assert.assertFalse(flow.onEnded())
        Assert.assertTrue(flow.onDown())
        Assert.assertTrue(flow.onEnded())
        Assert.assertFalse(flow.onEnded())
    }
}
