#pragma once

namespace tracktion { inline namespace engine { namespace midi_clock
{
void collect (MidiClip&, MidiList::TimeBase, juce::MidiMessageSequence&);

// Compare in edit time once, before block-relative clock conversions.
// CombiningNode inserts equal starts in reverse input order.
struct Pedal
{
    TimePosition at;
    const MidiClip* clip;
    int input;
    const juce::MidiMessage* local;

    bool operator< (const Pedal& other) const
    {
        if (at != other.at) return at < other.at;
        const auto a = clip->getPosition().getStart(), b = other.clip->getPosition().getStart();
        return a == b ? input > other.input : a < b;
    }
};

inline TimePosition editTime (const MidiClip& clip, MidiList::TimeBase tb, double t)
{
    if (tb == MidiList::TimeBase::seconds)
        return clip.getPosition().getStart() + TimeDuration::fromSeconds (t);

    if (tb == MidiList::TimeBase::beatsRaw)
        return clip.getTimeOfContentBeat (BeatPosition::fromBeats (t));

    return clip.edit.tempoSequence.toTime (clip.getStartBeat() + BeatDuration::fromBeats (t));
}
}}}
