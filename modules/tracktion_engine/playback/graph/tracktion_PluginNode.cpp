/*
    ,--.                     ,--.     ,--.  ,--.
  ,-'  '-.,--.--.,--,--.,---.|  |,-.,-'  '-.`--' ,---. ,--,--,      Copyright 2024
  '-.  .-'|  .--' ,-.  | .--'|     /'-.  .-',--.| .-. ||      \   Tracktion Software
    |  |  |  |  \ '-'  \ `--.|  \  \  |  |  |  |' '-' '|  ||  |       Corporation
    `---' `--'   `--`--'`---'`--'`--' `---' `--' `---' `--''--'    www.tracktion.com

    Tracktion Engine uses a GPL/commercial licence - see LICENCE.md for details.
*/

#pragma once

namespace tracktion { inline namespace engine
{

namespace
{
    static bool shouldUseFineGrainAutomation (Plugin& p)
    {
        if (! p.isAutomationNeeded())
            return false;

        if (p.engine.getPluginManager().canUseFineGrainAutomation)
            return p.engine.getPluginManager().canUseFineGrainAutomation (p);

        return true;
    }
}

//==============================================================================
PluginNode::PluginNode (std::unique_ptr<Node> inputNode,
                        tracktion::engine::Plugin::Ptr pluginToProcess,
                        double sampleRateToUse, int blockSizeToUse,
                        const TrackMuteState* trackMuteStateToUse,
                        ProcessState& processStateToUse,
                        bool rendering, bool canBalanceLatency,
                        int maxNumChannelsToUse)
    : TracktionEngineNode (processStateToUse),
      input (std::move (inputNode)),
      plugin (std::move (pluginToProcess)),
      trackMuteState (trackMuteStateToUse),
      playHeadState (processStateToUse.playHeadState),
      isRendering (rendering),
      maxNumChannels (maxNumChannelsToUse),
      balanceLatency (canBalanceLatency)
{
    jassert (input != nullptr);
    jassert (plugin != nullptr);
    initialisePlugin (sampleRateToUse, blockSizeToUse);
}

PluginNode::~PluginNode()
{
    if (isInitialised && ! plugin->baseClassNeedsInitialising())
        plugin->baseClassDeinitialise();
}

//==============================================================================
tracktion::graph::NodeProperties PluginNode::getNodeProperties()
{
    if (cachedNodeProperties)
        return *cachedNodeProperties;

    auto props = input->getNodeProperties();

    // Assume a stereo output here to corretly initialise plugins
    // We might need to modify this to return a number of channels passed as an argument if there are differences with mono renders
    props.numberOfChannels = juce::jmax (2, props.numberOfChannels, plugin->getNumOutputChannelsGivenInputs (std::max (2, props.numberOfChannels)));

    if (maxNumChannels > 0)
        props.numberOfChannels = std::min (maxNumChannels, props.numberOfChannels);

    props.hasAudio = props.hasAudio || plugin->producesAudioWhenNoAudioInput();
    props.hasMidi  = props.hasMidi || plugin->takesMidiInput();
    props.latencyNumSamples = std::max (0, props.latencyNumSamples + latencyNumSamples);

    if (props.nodeID != 0)
        hash_combine (props.nodeID, (size_t) plugin->itemID.getRawID());
    else
        props.nodeID = (size_t) plugin->itemID.getRawID();

    if (isPrepared)
        cachedNodeProperties = props;

    return props;
}

void PluginNode::prepareToPlay (const tracktion::graph::PlaybackInitialisationInfo& info)
{
    juce::ignoreUnused (info);
    jassert (sampleRate == info.sampleRate);
    jassert (! isPrepared); // Is this being called multiple times?

    auto props = getNodeProperties();

    if (props.latencyNumSamples > 0)
        automationAdjustmentTime = TimeDuration::fromSamples (-props.latencyNumSamples, sampleRate);

    wholeBlockMidi = dynamic_cast<WholeBlockMidiProcessor*> (plugin.get());
    if (wholeBlockMidi != nullptr)
    {
        // The first slice swaps these buffers every block.
        const auto count = wholeBlockMidi->getMidiBufferCapacity (info.blockSize);
        midiMessageArray.reserve (count);
        reserveMidiOutput (*this, count);

        // The graph is ordered inputs first. A single-consumer meter or live
        // output swaps its own array upstream, including in chains of meters.
        Node* previous = this;
        for (auto* node : info.nodeGraph.orderedNodes)
        {
            if (previous->numOutputNodes != 1)
                break;

            if (dynamic_cast<LevelMeasurerProcessingNode*> (node) == nullptr
                && dynamic_cast<LevelMeasuringNode*> (node) == nullptr
                && dynamic_cast<LiveMidiOutputNode*> (node) == nullptr)
                continue;

            if (node->getDirectInputNodes().front() == previous)
            {
                reserveMidiOutput (*node, count);
                previous = node;
            }
        }
    }
    else if (shouldUseFineGrainAutomation (*plugin))
        subBlockSizeToUse = std::max (128, 128 * juce::roundToInt (info.sampleRate / 44100.0));

    canProcessBypassed = balanceLatency
                            && dynamic_cast<ExternalPlugin*> (plugin.get()) != nullptr
                            && latencyNumSamples > 0;

    if (canProcessBypassed)
    {
        replaceLatencyProcessorIfPossible (info.nodeGraphToReplace);

        if (! latencyProcessor)
        {
            latencyProcessor = std::make_shared<tracktion::graph::LatencyProcessor>();
            latencyProcessor->setLatencyNumSamples (latencyNumSamples);
            latencyProcessor->prepareToPlay (info.sampleRate, info.blockSize, props.numberOfChannels);
        }
    }

    isPrepared = true;

    if (info.enableNodeMemorySharing && input->numOutputNodes == 1)
    {
        const auto inputNumChannels = input->getNodeProperties().numberOfChannels;
        const auto desiredNumChannels = props.numberOfChannels;

        if (inputNumChannels >= desiredNumChannels)
        {
            canUseSourceBuffers = true;
            setOptimisations ({ tracktion::graph::ClearBuffers::no,
                                tracktion::graph::AllocateAudioBuffer::no });
        }
    }
}

void PluginNode::prefetchBlock (juce::Range<int64_t>)
{
    plugin->prepareForNextBlock (getEditTimeRange().getStart());
}

void PluginNode::preProcess (choc::buffer::FrameCount, juce::Range<int64_t>)
{
    if (canUseSourceBuffers)
        setBufferViewToUse (input.get(), input->getProcessedOutput().audio);
}

void PluginNode::setMasterInput (Plugin& owner, PostMasterProcessorProvider& provider, double rate)
{
    masterInput = std::make_unique<MasterInput>();
    masterInput->plugin = &owner;
    masterInput->processor = provider.createMasterProcessor (rate);
}

void PluginNode::setMasterOutput (PluginNode& source, PostMasterProcessorProvider& provider, double rate)
{
    masterSource = source.masterInput.get();
    masterOutput = provider.createMasterProcessor (rate);
}

void PluginNode::processMasterInput (choc::buffer::ChannelArrayView<float> audio) noexcept
{
    masterInput->enabled = masterInput->plugin->isEnabled();

    if (audio.getNumChannels() >= 1 && audio.getNumChannels() <= 2)
    {
        auto buffer = toAudioBuffer (audio);
        masterInput->processor->process (buffer, masterInput->enabled, playHeadState.didPlayheadJump());
    }
}

void PluginNode::process (ProcessContext& pc)
{
    auto inputBuffers = input->getProcessedOutput();
    auto& inputAudioBlock = inputBuffers.audio;

    auto& outputBuffers = pc.buffers;
    auto outputAudioView = outputBuffers.audio;
    const auto blockNumSamples = inputAudioBlock.getNumFrames();
    jassert (inputAudioBlock.getNumFrames() == outputAudioView.getNumFrames());

    const auto numInputChannelsToCopy = std::min (inputAudioBlock.getNumChannels(),
                                                  outputAudioView.getNumChannels());

    if (latencyProcessor)
    {
        if (numInputChannelsToCopy > 0)
            latencyProcessor->writeAudio (inputAudioBlock.getFirstChannels (numInputChannelsToCopy));

        latencyProcessor->writeMIDI (inputBuffers.midi);
    }

    // Copy the inputs to the outputs, then process using the
    // output buffers as that will be the correct size
    if (numInputChannelsToCopy > 0)
        tracktion::graph::copyIfNotAliased (outputAudioView.getFirstChannels (numInputChannelsToCopy),
                                            inputAudioBlock.getFirstChannels (numInputChannelsToCopy));

    if (masterInput && masterSource == masterInput.get())
        processMasterInput (outputAudioView);

    // Init block
    auto subBlockSize = subBlockSizeToUse < 0 ? blockNumSamples
                                              : (choc::buffer::FrameCount) subBlockSizeToUse;

    choc::buffer::FrameCount numSamplesDone = 0;
    auto numSamplesLeft = blockNumSamples;

    bool shouldProcessPlugin = canProcessBypassed || plugin->isEnabled();
    bool isAllNotesOff = inputBuffers.midi.isAllNotesOff;

    if (playHeadState.didPlayheadJump())
        isAllNotesOff = true;

    if (trackMuteState != nullptr)
    {
        if (! trackMuteState->shouldTrackContentsBeProcessed())
        {
            shouldProcessPlugin = shouldProcessPlugin && trackMuteState->shouldTrackBeAudible();

            if (trackMuteState->wasJustMuted())
                isAllNotesOff = true;
        }
    }

    const auto blockTimeRange = getEditTimeRange();
    auto inputMidiIter = inputBuffers.midi.begin();
#if defined (TRACKTION_ENABLE_SAMPLE_ACCURATE_FOUROSC) && TRACKTION_ENABLE_SAMPLE_ACCURATE_FOUROSC
    const bool sliceFourOsc = shouldProcessPlugin && inputBuffers.midi.isNotEmpty()
                              && dynamic_cast<FourOscPlugin*> (plugin.get()) != nullptr;
    double sliceStartStamp = -std::numeric_limits<double>::infinity();
#endif

    // Process in blocks
    for (int subBlockNum = 0;; ++subBlockNum)
    {
        auto numSamplesThisBlock = std::min (subBlockSize, numSamplesLeft);

        auto outputAudioBuffer = toAudioBuffer (outputAudioView.getFrameRange (frameRangeWithStartAndLength (numSamplesDone, numSamplesThisBlock)));

        const auto blockPropStart = (numSamplesDone / (double) blockNumSamples);
        const auto blockPropEnd = ((numSamplesDone + numSamplesThisBlock) / (double) blockNumSamples);
        const auto subBlockTimeRange = TimeRange (toPosition (blockTimeRange.getLength()) * blockPropStart,
                                                  toPosition (blockTimeRange.getLength()) * blockPropEnd);

        midiMessageArray.clear();
        midiMessageArray.isAllNotesOff = isAllNotesOff;

        // Release owned notes before passing through new input at the same timestamp.
        if (! shouldProcessPlugin && wholeBlockMidi != nullptr)
            wholeBlockMidi->flushBypassedMidi (midiMessageArray, inputBuffers.midi);

#if defined (TRACKTION_ENABLE_SAMPLE_ACCURATE_FOUROSC) && TRACKTION_ENABLE_SAMPLE_ACCURATE_FOUROSC
        if (sliceFourOsc)
        {
            // MIDI uses audio frames even with a stationary edit clock. Find
            // the first stamp rounding into the next slice. Division can
            // round to either neighbour of the multiplication threshold.
            const auto endFrame = numSamplesDone + numSamplesThisBlock;
            double endStamp = blockNumSamples / sampleRate;
            if (endFrame < blockNumSamples)
            {
                const double edge = endFrame - 0.5;
                endStamp = edge / sampleRate;
                const auto previous = std::nextafter (endStamp, 0.0);
                if (endStamp * sampleRate < edge)
                    endStamp = std::nextafter (endStamp, blockNumSamples / sampleRate);
                else if (previous * sampleRate >= edge)
                    endStamp = previous;
            }

            // Half-open windows partition unordered input including ties.
            // Map each owned stamp just once, clamping only at the block end.
            for (const auto& event : inputBuffers.midi)
            {
                const auto stamp = event.getTimeStamp();
                if (std::isfinite (stamp) && stamp >= sliceStartStamp && stamp < endStamp)
                {
                    if (subBlockSize >= blockNumSamples)
                    {
                        midiMessageArray.add (event);
                        continue;
                    }

                    const auto position = std::max (0.0, stamp) * sampleRate + 0.5;
                    const auto frame = std::min ((choc::buffer::FrameCount) position, blockNumSamples - 1);
                    midiMessageArray.addMidiMessage (event, (frame - numSamplesDone) / sampleRate, event.mpeSourceID);
                }
            }

            sliceStartStamp = endStamp;
        }
        else
#endif
        for (auto end = inputBuffers.midi.end(); inputMidiIter != end; ++inputMidiIter)
        {
            const auto timestamp = inputMidiIter->getTimeStamp();

            // If the time range is empty, we need to pass through all the MIDI as it means the playhead is stopped
            if (! subBlockTimeRange.isEmpty()
                && timestamp >= subBlockTimeRange.getEnd().inSeconds())
               break;

            midiMessageArray.addMidiMessage (*inputMidiIter,
                                             timestamp - subBlockTimeRange.getStart().inSeconds(),
                                             inputMidiIter->mpeSourceID);
        }

        // Process the plugin
        if (shouldProcessPlugin)
            plugin->applyToBufferWithAutomation (getPluginRenderContext ({ blockTimeRange.getStart() + toDuration (subBlockTimeRange.getStart()),
                                                                           blockTimeRange.getStart() + toDuration (subBlockTimeRange.getEnd()) },
                                                                         outputAudioBuffer));

        if (masterOutput && outputAudioBuffer.getNumChannels() >= 1 && outputAudioBuffer.getNumChannels() <= 2)
            masterOutput->process (outputAudioBuffer, masterSource->enabled,
                                   subBlockNum == 0 && playHeadState.didPlayheadJump());

#if defined (TRACKTION_ENABLE_SAMPLE_ACCURATE_FOUROSC) && TRACKTION_ENABLE_SAMPLE_ACCURATE_FOUROSC
        // Downstream nodes receive block-relative times, never slice offsets.
        if (sliceFourOsc && numSamplesDone != 0)
            midiMessageArray.addToTimestamps (numSamplesDone / sampleRate);
#endif

        // Then copy the buffers to the outputs
        if (subBlockNum == 0)
            outputBuffers.midi.swapWith (midiMessageArray);
        else
            outputBuffers.midi.mergeFrom (midiMessageArray);

        numSamplesDone += numSamplesThisBlock;
        numSamplesLeft -= numSamplesThisBlock;

        if (numSamplesLeft == 0)
            break;

        isAllNotesOff = false;
    }

    // If the plugin was bypassed, use the delayed audio
    if (latencyProcessor)
    {
        // A slightly better approach would be to crossfade between the processed and latency block to minimise any discrepancies
        if (plugin->isEnabled())
        {
            auto numSamples = (int) blockNumSamples;
            latencyProcessor->clearAudio (numSamples);
            latencyProcessor->clearMIDI (numSamples);
        }
        else
        {
            outputBuffers.midi.clear();

            // If no inputs have been added to the fifo, there won't be any samples available so skip
            if (numInputChannelsToCopy > 0)
                latencyProcessor->readAudioOverwriting (outputAudioView);

            latencyProcessor->readMIDI (outputBuffers.midi, (int) blockNumSamples);
        }
    }

    // Some plugins flake and add NaNs so zero these out to avoid killing all the audio downstream
    sanitise (outputAudioView);

    if (masterInput && masterSource != masterInput.get())
        processMasterInput (outputAudioView);
}

//==============================================================================
void PluginNode::initialisePlugin (double sampleRateToUse, int blockSizeToUse)
{
    plugin->baseClassInitialise ({ 0_tp, sampleRateToUse, blockSizeToUse });
    isInitialised = true;

    sampleRate = sampleRateToUse;
    latencyNumSamples = juce::roundToInt (plugin->getLatencySeconds() * sampleRate);
}

PluginRenderContext PluginNode::getPluginRenderContext (TimeRange editTime, juce::AudioBuffer<float>& destBuffer)
{
    PluginRenderContext context { &destBuffer,
             juce::AudioChannelSet::canonicalChannelSet (destBuffer.getNumChannels()),
             0, destBuffer.getNumSamples(),
             &midiMessageArray, 0.0,
             editTime + automationAdjustmentTime,
             playHeadState.playHead.isPlaying(), playHeadState.playHead.isUserDragging(),
             isRendering, canProcessBypassed };
    if (const auto* preparedPosition = getProcessState().getTempoSequencePosition())
    {
        auto position = *preparedPosition;
        position.set (context.editTime.getStart());
        context.tempoBpm = position.getTempo();
    }
    return context;
}

void PluginNode::replaceLatencyProcessorIfPossible (NodeGraph* nodeGraphToReplace)
{
    if (nodeGraphToReplace == nullptr)
        return;

    const auto props = getNodeProperties();
    const auto nodeIDToLookFor = props.nodeID;

    if (nodeIDToLookFor == 0)
        return;

    if (auto oldNode = findNodeWithID<PluginNode> (*nodeGraphToReplace, nodeIDToLookFor))
    {
        if (! oldNode->latencyProcessor)
            return;

        if (! latencyProcessor)
        {
            if (oldNode->latencyProcessor->hasConfiguration (latencyNumSamples, sampleRate, props.numberOfChannels))
                latencyProcessor = oldNode->latencyProcessor;

            return;
        }

        if (latencyProcessor->hasSameConfigurationAs (*oldNode->latencyProcessor))
            latencyProcessor = oldNode->latencyProcessor;
    }
}

}} // namespace tracktion { inline namespace engine
