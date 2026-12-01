/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#pragma once

#include <QStringList>

class QDrag;

/** Shows what is dragged next to the pointer: the file's icon and name, or the start of the text. Needs the drag's data set. */
void labelDrag(QDrag *drag);

/**
 * What Phone Leap's pointer dragged out of the phone: a drag of the computer's own, which hangs on the pointer with no window.
 * Releasing a button still held drops it; where it was let go before the content arrived, a click does. Escape cancels.
 * Returns once the application is to quit.
 */
int carryDrag(const QStringList &files, const QString &textFile);
