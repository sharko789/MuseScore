/*
 * SPDX-License-Identifier: GPL-3.0-only
 * MuseScore-Studio-CLA-applies
 *
 * MuseScore Studio
 * Music Composition & Notation
 *
 * Copyright (C) 2021 MuseScore Limited and others
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 3 as
 * published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "spannersmetaparser.h"

#include <algorithm>
#include <cmath>

#include "compat/midi/easeinout.h"

#include "dom/glissando.h"
#include "dom/note.h"
#include "dom/spanner.h"
#include "dom/trill.h"
#include "dom/pedal.h"

#include "playback/utils/pitchutils.h"
#include "playback/filters/spannerfilter.h"

using namespace mu::engraving;
using namespace muse;

namespace {

constexpr int PERCENT_TO_PATTERN_POSITION_RATIO = mpe::HUNDRED_PERCENT / 100;

//! Sample the source pitch offset curve at the given position,
//! interpolating linearly between the nearest pattern positions.
mpe::pitch_level_t sampleSourcePitchOffset(const mpe::PitchPattern& source, const mpe::duration_percentage_t position)
{
    if (source.pitchOffsetMap.empty()) {
        return 0;
    }

    if (position <= source.pitchOffsetMap.begin()->first) {
        return source.pitchOffsetMap.begin()->second;
    }

    if (position >= source.pitchOffsetMap.rbegin()->first) {
        return source.pitchOffsetMap.rbegin()->second;
    }

    auto upper = source.pitchOffsetMap.lower_bound(position);
    auto lower = std::prev(upper);

    const double ratio = static_cast<double>(position - lower->first) /
                         static_cast<double>(upper->first - lower->first);

    return static_cast<mpe::pitch_level_t>(std::lround(lower->second + ratio * (upper->second - lower->second)));
}

//! Reshape the pitch pattern of a continuous (portamento) glissando according to the
//! ease in, ease out and start delay values set on the spanner:
//! - the pitch is held at the starting note until the start delay percentage of the
//!   glissando duration has elapsed;
//! - the remaining pitch change is distributed over the rest of the duration following
//!   the same transfer curve the legacy renderer used for glissando bends.
//! Values 0 for all three parameters leave the profile pattern untouched.
void applyGlissandoPitchShaping(mpe::ArticulationPattern& pattern, const Glissando* glissando)
{
    const int easeIn = glissando->easeIn();
    const int easeOut = glissando->easeOut();
    const int startDelay = std::clamp(glissando->startDelay(), 0, 100);

    if (easeIn == 0 && easeOut == 0 && startDelay == 0) {
        return;
    }

    const EaseInOut ease(easeIn / 100.0, easeOut / 100.0);
    const mpe::duration_percentage_t delayPosition = startDelay * PERCENT_TO_PATTERN_POSITION_RATIO;

    for (auto& segmentPair : pattern) {
        mpe::PitchPattern& pitchPattern = segmentPair.second.pitchPattern;
        if (pitchPattern.pitchOffsetMap.empty()) {
            continue;
        }

        const mpe::PitchPattern sourcePattern = pitchPattern;

        for (auto& valuePair : pitchPattern.pitchOffsetMap) {
            const mpe::duration_percentage_t position = valuePair.first;
            if (position <= delayPosition) {
                valuePair.second = 0;
                continue;
            }

            const double rampProgress = static_cast<double>(position - delayPosition) /
                                        static_cast<double>(mpe::HUNDRED_PERCENT - delayPosition);

            const double easedProgress = ease.YfromX(rampProgress);
            const mpe::duration_percentage_t sourcePosition = static_cast<mpe::duration_percentage_t>(
                std::lround(easedProgress * mpe::HUNDRED_PERCENT));

            valuePair.second = sampleSourcePitchOffset(sourcePattern, sourcePosition);
        }
    }
}

} // namespace

bool SpannersMetaParser::isAbleToParse(const EngravingItem* spannerItem)
{
    static const std::unordered_set<ElementType> SUPPORTED_TYPES {
        ElementType::SLUR,
        ElementType::HAMMER_ON_PULL_OFF,
        ElementType::PEDAL,
        ElementType::LET_RING,
        ElementType::PALM_MUTE,
        ElementType::TRILL,
        ElementType::GLISSANDO,
        ElementType::GUITAR_BEND,
        ElementType::VIBRATO,
    };

    return muse::contains(SUPPORTED_TYPES, spannerItem->type());
}

void SpannersMetaParser::doParse(const EngravingItem* item, const RenderingContext& spannerCtx, mpe::ArticulationMap& result)
{
    IF_ASSERT_FAILED(item->isSpanner()) {
        return;
    }

    const Spanner* spanner = toSpanner(item);
    if (!spanner->playSpanner()) {
        return;
    }

    const int overallDurationTicks = SpannerFilter::spannerActualDurationTicks(spanner, spannerCtx.nominalDurationTicks);

    mpe::ArticulationType type = mpe::ArticulationType::Undefined;
    mpe::pitch_level_t overallPitchRange = 0;
    mpe::dynamic_level_t overallDynamicRange = 0;
    const Glissando* glissando = nullptr;

    switch (spanner->type()) {
    case ElementType::SLUR:
    case ElementType::HAMMER_ON_PULL_OFF:
        type = mpe::ArticulationType::Legato;
        break;
    case ElementType::PEDAL:
    case ElementType::LET_RING:
        type = mpe::ArticulationType::Pedal;
        break;
    case ElementType::PALM_MUTE:
        type = mpe::ArticulationType::PalmMute;
        break;
    case ElementType::GUITAR_BEND:
        type = mpe::ArticulationType::Multibend;
        break;
    case ElementType::VIBRATO:
        type = mpe::ArticulationType::Vibrato;
        break;
    case ElementType::TRILL: {
        const Trill* trill = toTrill(spanner);

        if (trill->trillType() == TrillType::TRILL_LINE) {
            type = mpe::ArticulationType::Trill;
        } else if (trill->trillType() == TrillType::UPPRALL_LINE) {
            type = mpe::ArticulationType::UpPrall;
        } else if (trill->trillType() == TrillType::DOWNPRALL_LINE) {
            type = mpe::ArticulationType::PrallDown;
        } else if (trill->trillType() == TrillType::PRALLPRALL_LINE) {
            type = mpe::ArticulationType::LinePrall;
        }
        break;
    }
    case ElementType::GLISSANDO: {
        glissando = toGlissando(spanner);
        const Note* startNote = toNote(glissando->startElement());
        const Note* endNote = toNote(glissando->endElement());

        if (!startNote || !endNote) {
            break;
        }

        if (glissando->glissandoStyle() == GlissandoStyle::PORTAMENTO) {
            type = mpe::ArticulationType::ContinuousGlissando;
        } else {
            type = mpe::ArticulationType::DiscreteGlissando;
        }

        int startNoteTpc = startNote->playingTpc();
        int endNoteTpc = endNote->playingTpc();

        mpe::PitchClass startNotePitchClass = pitchClassFromTpc(startNoteTpc);
        mpe::PitchClass endNotePitchClass = pitchClassFromTpc(endNoteTpc);

        mpe::octave_t startNoteOctave = actualOctave(startNote->playingOctave(), startNotePitchClass, tpc2alter(startNoteTpc));
        mpe::octave_t endNoteOctave = actualOctave(endNote->playingOctave(), endNotePitchClass, tpc2alter(endNoteTpc));

        overallPitchRange = mpe::pitchLevelDiff(endNotePitchClass, endNoteOctave, startNotePitchClass, startNoteOctave);

        break;
    }
    default:
        break;
    }

    if (type == mpe::ArticulationType::Undefined) {
        return;
    }

    const mpe::ArticulationPattern& pattern = spannerCtx.profile->pattern(type);
    if (pattern.empty()) {
        return;
    }

    mpe::ArticulationMeta articulationMeta;
    articulationMeta.type = type;
    articulationMeta.pattern = pattern;

    if (type == mpe::ArticulationType::ContinuousGlissando && glissando) {
        applyGlissandoPitchShaping(articulationMeta.pattern, glissando);
    }

    articulationMeta.timestamp = spannerCtx.nominalTimestamp;
    articulationMeta.overallPitchChangesRange = overallPitchRange;
    articulationMeta.overallDynamicChangesRange = overallDynamicRange;
    articulationMeta.overallDuration = durationFromStartAndTicks(spannerCtx.score,
                                                                 spannerCtx.nominalPositionStartTick,
                                                                 overallDurationTicks,
                                                                 spannerCtx.positionTickOffset);

    appendArticulationData(std::move(articulationMeta), result);
}
