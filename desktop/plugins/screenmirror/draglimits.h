/**
 * SPDX-FileCopyrightText: 2026 KDE Connect contributors
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#pragma once

#include <QtTypes>

/** What the phone takes of something dragged onto a mirror window (the phone cuts or refuses more). */
namespace DragLimits
{
constexpr qsizetype MaxText = 100000;
constexpr qint64 MaxFileBytes = 50 * 1024 * 1024;
}
