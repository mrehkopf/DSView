/*
 * This file is part of the DSView project.
 * DSView is based on PulseView.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301 USA
 */

#ifndef DSVIEW_PV_UI_CONTRAST_H
#define DSVIEW_PV_UI_CONTRAST_H

#include <QColor>
#include <algorithm>
#include <cmath>

// WCAG 2 contrast for colours painted on the waveform and in the header:
// lines and marks need 3:1 against the canvas, text 4.5:1 against its fill.
namespace ui
{
    // The colour seen when fill is painted over back, by fill's alpha.
    inline QColor blend_over(const QColor &fill, const QColor &back)
    {
        const double a = fill.alphaF();
        return QColor::fromRgbF(fill.redF() * a + back.redF() * (1 - a),
                                fill.greenF() * a + back.greenF() * (1 - a),
                                fill.blueF() * a + back.blueF() * (1 - a));
    }

    inline double relative_luminance(const QColor &c)
    {
        auto lin = [](double v) {
            return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
        };
        return 0.2126 * lin(c.redF()) + 0.7152 * lin(c.greenF()) + 0.0722 * lin(c.blueF());
    }

    // Contrast of fill (blended over back) against back.
    inline double contrast_ratio(const QColor &fill, const QColor &back)
    {
        const double a = relative_luminance(blend_over(fill, back));
        const double b = relative_luminance(back);
        return (std::max(a, b) + 0.05) / (std::min(a, b) + 0.05);
    }

    // Black or white, whichever reads better on fill (blended over back).
    inline QColor text_colour_on(const QColor &fill, const QColor &back = QColor(Qt::white))
    {
        const double l = relative_luminance(blend_over(fill, back));
        return (l + 0.05) / 0.05 > 1.05 / (l + 0.05) ? QColor(Qt::black) : QColor(Qt::white);
    }

    // c itself if it reaches min_ratio against back; otherwise the nearest
    // shade of it that does: lighter on a dark back, darker on a light one.
    // Hue, saturation and alpha stay, so the colour keeps its name.
    inline QColor legible_on(const QColor &c, const QColor &back, double min_ratio = 3.0)
    {
        if (!c.isValid() || !back.isValid() || contrast_ratio(c, back) >= min_ratio)
            return c;

        const bool lighten = relative_luminance(back) < 0.18;
        float h, s, l, a;
        c.getHslF(&h, &s, &l, &a);
        if (h < 0)
            h = 0;   // achromatic

        QColor shade = c;
        for (int i = 1; i <= 100; i++) {
            const float nl = lighten ? std::min(1.0f, l + i * 0.01f)
                                     : std::max(0.0f, l - i * 0.01f);
            shade = QColor::fromHslF(h, s, nl, a);
            if (contrast_ratio(shade, back) >= min_ratio || nl <= 0.0f || nl >= 1.0f)
                break;
        }
        return shade;
    }

} // namespace ui

#endif
