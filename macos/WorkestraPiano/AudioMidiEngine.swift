import Foundation
import AVFoundation
import AudioToolbox
import CoreAudio
import CoreMIDI

final class AudioMidiEngine {
    typealias EventEmitter = (_ type: String, _ payload: [String: Any]) -> Void

    private let emitEvent: EventEmitter
    private let audioQueue = DispatchQueue(label: "com.amostralab.workestrapiano.audio", qos: .userInteractive)
    private let midiQueue = DispatchQueue(label: "com.amostralab.workestrapiano.midi", qos: .userInteractive)
    private let cpuQueue = DispatchQueue(label: "com.amostralab.workestrapiano.cpu", qos: .utility)
    private var cpuTimer: DispatchSourceTimer?
    private var smoothedCpuLoad: Double = 0.0
    private var lastCpuSentPercent: Int = -1

    private var engine = AVAudioEngine()
    private var dsp: WorkestraNativeDSP!
    private var sourceNode: AVAudioSourceNode?
    private var fixedNodes: [AVAudioNode] = []
    private var meterTapInstalled = false
    private var isRebuildingGraph = false
    private var graphTier: Int = 0
    private var masterVolume: Float = 0.768
    private var configObserver: NSObjectProtocol?
    private var defaultDeviceListenerBlock: AudioObjectPropertyListenerBlock?
    private var pendingReconfigWorkItem: DispatchWorkItem?
    private var lastRebuildAt: CFAbsoluteTime = 0
    private let stateLock = NSLock()

    // 5 Sampler instances (AudioToolbox AUv2 Apple Sampler natively powered by CoreAudio)
    private let pianoSamplerA = AVAudioUnitSampler()
    private let pianoSamplerB = AVAudioUnitSampler()
    private let stringsSamplerA = AVAudioUnitSampler()
    private let stringsSamplerB = AVAudioUnitSampler()
    private let synthSamplerA = AVAudioUnitSampler()

    // Channel mixers & Filters
    private let pianoGainA = AVAudioMixerNode()
    private let pianoGainB = AVAudioMixerNode()
    private let pianoSectionMixer = AVAudioMixerNode()
    private let pianoTimbreEQ = AVAudioUnitEQ(numberOfBands: 1)

    private let stringsGainA = AVAudioMixerNode()
    private let stringsGainB = AVAudioMixerNode()
    private let stringsFilterA = AVAudioUnitEQ(numberOfBands: 1)
    private let stringsFilterB = AVAudioUnitEQ(numberOfBands: 1)
    private let stringsSectionMixer = AVAudioMixerNode()

    private let synthSampleGain = AVAudioMixerNode()

    // Global FX bus (EQ -> Delay -> Reverb -> MainMixer -> Output)
    private let preFxBus = AVAudioMixerNode()
    private let masterEQ = AVAudioUnitEQ(numberOfBands: 3)
    private let delayUnit = AVAudioUnitDelay()
    private let reverbUnit = AVAudioUnitReverb()

    private var sampleRate: Double = 44100.0
    private var stereoFormat: AVAudioFormat!
    private var currentDeviceUID: String = "default"
    private var currentInputDeviceUID: String = "default"
    private var audioDriverMode: String = "coreaudio" // "coreaudio" | "coreaudio-direct"
    private var savedMissingOutputUID: String?
    private var savedMissingInputUID: String?
    private var activeOutputChannels: [Int]? = nil // nil = all enabled
    private var activeInputChannels: [Int]? = nil  // nil = all enabled
    private var targetBufferFrames: Int = 256
    private var lastMeterSent: CFAbsoluteTime = 0
    private var lastMeterWasZero: Bool = true
    private var lastVisualMidiCC: CFAbsoluteTime = 0
    private var devicesListenerBlock: AudioObjectPropertyListenerBlock?
    private var defaultInputListenerBlock: AudioObjectPropertyListenerBlock?
    private var lastAudioWarning: String?
    private var discreteGraphActive: Bool = false

    // Discrete multi-channel routing (> 2 ch) nodes
    private var multiOutputMixer: AVAudioMixerNode?
    private var routerPianoA: AVAudioUnitEffect?
    private var routerPianoB: AVAudioUnitEffect?
    private var routerSynthC: AVAudioUnitEffect?
    private var routerSynthSample: AVAudioUnitEffect?
    private var routerMainBus: AVAudioUnitEffect?

    // Per-program independent instrument routing ("main", "off", "pair:0", "mono:0", ...)
    private var instrumentRouting: [String: String] = [
        "organ": "main",
        "rotary": "main",
        "pianoA": "main",
        "pianoB": "main",
        "synthA": "main",
        "synthB": "main",
        "synthC": "main"
    ]

    // Sample Pads & Custom Pad Timbre (Workstation mode - 100% CoreAudio/AVFoundation)
    private let padMixer = AVAudioMixerNode()
    private let padPlayers: [AVAudioPlayerNode] = (0..<16).map { _ in AVAudioPlayerNode() }
    private let padPreviewPlayer = AVAudioPlayerNode()
    private var padBuffers: [Int: AVAudioPCMBuffer] = [:]
    private var padGeneration: [Int: Int] = [:]

    private let padTimbreSampler = AVAudioUnitSampler()
    private let padTimbreMixer = AVAudioMixerNode()
    private enum PadTimbreKind { case nativeDSP, samplerSF2, audioLoop }
    private var padTimbreKind: PadTimbreKind = .nativeDSP
    private var activePadSamplerNote: UInt8?
    private var contPadPlaying: Bool = false
    private var contPadKey: Int = 0
    private var contPadOctave: Int = 0
    private var lastAudioError: String?
    private var lastMidiError: String?

    // Loaded state tracking
    private struct LoadedSamplerState {
        var url: URL?
        var bank: Int = 0
        var preset: Int = 0
        var active: Bool = true
        var gain: Float = 1.0
    }
    private var samplerStates: [String: LoadedSamplerState] = [
        "piano:A": LoadedSamplerState(),
        "piano:B": LoadedSamplerState(),
        "strings:A": LoadedSamplerState(),
        "strings:B": LoadedSamplerState(),
        "synth:A": LoadedSamplerState()
    ]

    // Routing state for direct low-latency CoreMIDI processing
    private struct LayerRouting {
        var on: Bool
        var level: Float = 0.8
        var octave: Int = 0
        var zone: String = "all"
    }
    private var sectionOn: [String: Bool] = ["organ": false, "piano": true, "synth": false, "strings": false]
    private var sectionOctave: [String: Int] = ["organ": 0, "piano": 0, "synth": 0, "strings": 0]
    private var sectionLevels: [String: Float] = ["organ": 0.85, "piano": 0.85, "synth": 0.85, "strings": 0.85]
    private var layerRouting: [String: [String: LayerRouting]] = [
        "organ": ["A": LayerRouting(on: true), "B": LayerRouting(on: false)],
        "piano": ["A": LayerRouting(on: true), "B": LayerRouting(on: false)],
        "synth": ["A": LayerRouting(on: true), "B": LayerRouting(on: false)],
        "strings": ["A": LayerRouting(on: true), "B": LayerRouting(on: false)]
    ]
    private var transpose: Int = 0
    private var splitNote: Int = 60
    private var velCurve: Double = 1.0
    private var directMidi: Bool = true
    private var synthIsSample: Bool = false
    private var heldKeys: [Int: [(section: String, layer: String, note: Int)]] = [:]

    // CoreMIDI
    private var midiClient = MIDIClientRef()
    private var midiInputPort = MIDIPortRef()
    private var midiOutputPort = MIDIPortRef()
    private var connectedSources: [MIDIEndpointRef: MIDIUniqueID] = [:]
    private var midiInputFilter: String = "all"
    private var enabledMidiInputIDs: Set<String>? = nil // nil = all devices
    private var midiChannelFilter: String = "all"
    private var midiOutputId: String = "none"
    private var midiThru: Bool = false
    private var midiLearnActive: Bool = false
    private var midiLearnArmed: Bool = false
    private var midiPacketsReceived: Int = 0
    private var midiConnectedCount: Int = 0
    private var midiProtocolMode: String = "uninitialized"

    // Foundation directories
    let soundsRootURL: URL
    let convertedCacheURL: URL

    init(emitEvent: @escaping EventEmitter) {
        self.emitEvent = emitEvent

        let fm = FileManager.default
        let musicURL = fm.urls(for: .musicDirectory, in: .userDomainMask).first
            ?? fm.homeDirectoryForCurrentUser.appendingPathComponent("Music")
        self.soundsRootURL = musicURL.appendingPathComponent("WorkestraPiano/Sounds", isDirectory: true)

        let appSupport = fm.urls(for: .applicationSupportDirectory, in: .userDomainMask).first
            ?? fm.homeDirectoryForCurrentUser.appendingPathComponent("Library/Application Support")
        self.convertedCacheURL = appSupport.appendingPathComponent("WorkestraPiano/ConvertedCache", isDirectory: true)

        try? fm.createDirectory(at: soundsRootURL, withIntermediateDirectories: true)
        try? fm.createDirectory(at: soundsRootURL.appendingPathComponent("Piano", isDirectory: true), withIntermediateDirectories: true)
        try? fm.createDirectory(at: soundsRootURL.appendingPathComponent("Strings", isDirectory: true), withIntermediateDirectories: true)
        try? fm.createDirectory(at: soundsRootURL.appendingPathComponent("Synth", isDirectory: true), withIntermediateDirectories: true)
        try? fm.createDirectory(at: convertedCacheURL, withIntermediateDirectories: true)

        setupAudioGraph()
        setupCoreMIDI()
        setupHardwareListeners()
        startCpuMonitor()
    }

    deinit {
        cpuTimer?.cancel()
        cpuTimer = nil
        if let obs = configObserver {
            NotificationCenter.default.removeObserver(obs)
        }
        if let block = defaultDeviceListenerBlock {
            var addr = AudioObjectPropertyAddress(
                mSelector: kAudioHardwarePropertyDefaultOutputDevice,
                mScope: kAudioObjectPropertyScopeGlobal,
                mElement: kAudioObjectPropertyElementMain
            )
            AudioObjectRemovePropertyListenerBlock(AudioObjectID(kAudioObjectSystemObject), &addr, audioQueue, block)
        }
        if let block = defaultInputListenerBlock {
            var addr = AudioObjectPropertyAddress(
                mSelector: kAudioHardwarePropertyDefaultInputDevice,
                mScope: kAudioObjectPropertyScopeGlobal,
                mElement: kAudioObjectPropertyElementMain
            )
            AudioObjectRemovePropertyListenerBlock(AudioObjectID(kAudioObjectSystemObject), &addr, audioQueue, block)
        }
        if let block = devicesListenerBlock {
            var addr = AudioObjectPropertyAddress(
                mSelector: kAudioHardwarePropertyDevices,
                mScope: kAudioObjectPropertyScopeGlobal,
                mElement: kAudioObjectPropertyElementMain
            )
            AudioObjectRemovePropertyListenerBlock(AudioObjectID(kAudioObjectSystemObject), &addr, audioQueue, block)
        }
        if meterTapInstalled {
            preFxBus.removeTap(onBus: 0)
            meterTapInstalled = false
        }
        engine.stop()
        if midiClient != 0 {
            MIDIClientDispose(midiClient)
        }
    }

    // MARK: - CoreAudio / AVAudioEngine Setup

    private func configureMaxFrames(_ unit: AVAudioUnit, frames: UInt32 = 4096) {
        var maxFrames = frames
        AudioUnitSetProperty(
            unit.audioUnit,
            kAudioUnitProperty_MaximumFramesPerSlice,
            kAudioUnitScope_Global,
            0,
            &maxFrames,
            UInt32(MemoryLayout<UInt32>.size)
        )
    }

    private func setupAudioGraph() {
        WorkestraChannelRouterAU.registerIfNeeded()
        let devID = WorkestraNativeDSP.defaultOutputDeviceID()
        let initialSR = WorkestraNativeDSP.sampleRate(forDevice: devID)
        self.sampleRate = initialSR > 0 ? initialSR : 44100.0
        self.dsp = WorkestraNativeDSP(sampleRate: self.sampleRate)

        var nodes: [AVAudioNode] = [
            pianoSamplerA, pianoSamplerB, pianoGainA, pianoGainB, pianoSectionMixer, pianoTimbreEQ,
            stringsSamplerA, stringsSamplerB, stringsGainA, stringsGainB, stringsFilterA, stringsFilterB, stringsSectionMixer,
            synthSamplerA, synthSampleGain,
            padMixer, padPreviewPlayer,
            padTimbreSampler, padTimbreMixer,
            preFxBus, masterEQ, delayUnit, reverbUnit
        ]
        nodes.append(contentsOf: padPlayers)
        self.fixedNodes = nodes
        for n in nodes {
            engine.attach(n)
        }

        configureEQDefaults()

        delayUnit.wetDryMix = 0
        delayUnit.delayTime = 0.4
        delayUnit.feedback = 35
        delayUnit.lowPassCutoff = 3800
        delayUnit.bypass = true

        reverbUnit.loadFactoryPreset(.mediumHall)
        reverbUnit.wetDryMix = 0
        reverbUnit.bypass = true

        engine.mainMixerNode.outputVolume = masterVolume
        pianoSectionMixer.outputVolume = 1.0
        stringsSectionMixer.outputVolume = 1.0
        preFxBus.outputVolume = 1.0

        connectAndStartAudioGraph(tier: audioDriverMode == "coreaudio-direct" ? 1 : 0)
    }

    private func registerEngineConfigObserver() {
        if let obs = configObserver {
            NotificationCenter.default.removeObserver(obs)
            configObserver = nil
        }
        configObserver = NotificationCenter.default.addObserver(
            forName: .AVAudioEngineConfigurationChange,
            object: engine,
            queue: nil
        ) { [weak self] _ in
            guard let self = self else { return }
            self.scheduleGraphRebuild(reason: "AVAudioEngineConfigurationChange")
        }
    }

    private func attachIfNeeded(_ node: AVAudioNode) {
        if node.engine !== engine {
            engine.attach(node)
        }
    }

    private func detachDiscreteNodes() {
        let aux: [AVAudioNode?] = [routerPianoA, routerPianoB, routerSynthC, routerSynthSample, routerMainBus, multiOutputMixer]
        for nodeOpt in aux {
            if let n = nodeOpt, n.engine === engine {
                engine.disconnectNodeOutput(n)
                engine.detach(n)
            }
        }
        multiOutputMixer = nil
        routerPianoA = nil
        routerPianoB = nil
        routerSynthC = nil
        routerSynthSample = nil
        routerMainBus = nil
        discreteGraphActive = false
    }

    private func detachAllFromCurrentEngine() {
        detachDiscreteNodes()
        for n in fixedNodes where n.engine === engine {
            engine.disconnectNodeOutput(n)
            engine.detach(n)
        }
        if let sn = sourceNode, sn.engine === engine {
            engine.disconnectNodeOutput(sn)
            engine.detach(sn)
        }
        engine.disconnectNodeOutput(engine.mainMixerNode)
    }

    private struct ParsedRoute {
        var chL: Int
        var chR: Int
        var mono: Bool
        var muted: Bool
        var fallbackToMain: Bool
    }

    private func parseRoute(_ spec: String, hwChannels: Int) -> ParsedRoute {
        if spec == "off" {
            return ParsedRoute(chL: -1, chR: -1, mono: false, muted: true, fallbackToMain: false)
        }
        if spec == "main" || spec.isEmpty {
            return ParsedRoute(chL: 0, chR: hwChannels >= 2 ? 1 : 0, mono: hwChannels == 1, muted: false, fallbackToMain: false)
        }
        if spec.hasPrefix("pair:"), let idx = Int(spec.dropFirst(5)) {
            if idx >= 0 && idx + 1 < hwChannels {
                return ParsedRoute(chL: idx, chR: idx + 1, mono: false, muted: false, fallbackToMain: false)
            }
            if idx >= 0 && idx < hwChannels {
                return ParsedRoute(chL: idx, chR: idx, mono: true, muted: false, fallbackToMain: false)
            }
            return ParsedRoute(chL: 0, chR: hwChannels >= 2 ? 1 : 0, mono: hwChannels == 1, muted: false, fallbackToMain: true)
        }
        if spec.hasPrefix("mono:"), let idx = Int(spec.dropFirst(5)) {
            if idx >= 0 && idx < hwChannels {
                return ParsedRoute(chL: idx, chR: idx, mono: true, muted: false, fallbackToMain: false)
            }
            return ParsedRoute(chL: 0, chR: hwChannels >= 2 ? 1 : 0, mono: hwChannels == 1, muted: false, fallbackToMain: true)
        }
        return ParsedRoute(chL: 0, chR: hwChannels >= 2 ? 1 : 0, mono: hwChannels == 1, muted: false, fallbackToMain: false)
    }

    private func routeNeedsDiscreteMultiChannel(hwChannels: Int) -> Bool {
        guard hwChannels > 2 else { return false }
        for (_, spec) in instrumentRouting {
            let parsed = parseRoute(spec, hwChannels: hwChannels)
            if !parsed.muted && (parsed.chL >= 2 || parsed.chR >= 2) {
                return true
            }
        }
        return false
    }

    private func computeOutputChannelMask(hwChannels: Int) -> UInt32 {
        guard let list = activeOutputChannels else {
            return 0xFFFFFFFF
        }
        var mask: UInt32 = 0
        for idx in list where idx >= 0 && idx < min(32, max(1, hwChannels)) {
            mask |= (1 << UInt32(idx))
        }
        return mask
    }

    private func syncRoutingToNodesAndDSP(hwChannels: Int) {
        let mask = computeOutputChannelMask(hwChannels: hwChannels)
        dsp.setOutputChannelMask(mask)

        for key in ["organ", "rotary", "synthA", "synthB"] {
            let spec = instrumentRouting[key] ?? "main"
            let r = parseRoute(spec, hwChannels: hwChannels)
            dsp.setDspRoute(key, leftChannel: Int32(r.chL), rightChannel: Int32(r.chR), mono: r.mono, muted: r.muted)
        }

        let applyRouter: (AVAudioUnitEffect?, String) -> Void = { unit, key in
            guard let router = unit?.auAudioUnit as? WorkestraChannelRouterAU else { return }
            let spec = self.instrumentRouting[key] ?? "main"
            let r = self.parseRoute(spec, hwChannels: hwChannels)
            router.targetLeftChannel = Int32(r.chL)
            router.targetRightChannel = Int32(r.chR)
            router.monoSum = r.mono
            router.muted = r.muted
            router.outputChannelMask = mask
        }
        applyRouter(routerPianoA, "pianoA")
        applyRouter(routerPianoB, "pianoB")
        applyRouter(routerSynthC, "synthC")
        applyRouter(routerSynthSample, "synthA")
        if let mainRouter = routerMainBus?.auAudioUnit as? WorkestraChannelRouterAU {
            mainRouter.targetLeftChannel = 0
            mainRouter.targetRightChannel = hwChannels >= 2 ? 1 : 0
            mainRouter.monoSum = hwChannels == 1
            mainRouter.muted = false
            mainRouter.outputChannelMask = mask
        }

        // Apply stereo hardware output channel mask when in stereo mode
        if !discreteGraphActive, let au = engine.outputNode.audioUnit {
            let allowL = (mask & 0x1) != 0
            let allowR = (mask & 0x2) != 0
            var chMap: [Int32] = (0..<max(2, hwChannels)).map { idx in
                if idx == 0 { return allowL ? 0 : -1 }
                if idx == 1 { return allowR ? 1 : -1 }
                return Int32(idx)
            }
            AudioUnitSetProperty(
                au,
                kAudioOutputUnitProperty_ChannelMap,
                kAudioUnitScope_Output,
                0,
                &chMap,
                UInt32(chMap.count * MemoryLayout<Int32>.size)
            )
        }
        updateSectionGains()
    }

    @discardableResult
    private func connectAndStartAudioGraph(tier: Int = 0) -> Bool {
        isRebuildingGraph = true
        lastRebuildAt = CFAbsoluteTimeGetCurrent()
        defer {
            isRebuildingGraph = false
            lastRebuildAt = CFAbsoluteTimeGetCurrent()
        }

        if meterTapInstalled {
            preFxBus.removeTap(onBus: 0)
            meterTapInstalled = false
        }
        if engine.isRunning {
            engine.stop()
        }

        // Tier 2 rebuilds with a brand-new AVAudioEngine and minimal direct routing (no EQs/FX/taps)
        if tier >= 2 {
            if let obs = configObserver {
                NotificationCenter.default.removeObserver(obs)
                configObserver = nil
            }
            detachAllFromCurrentEngine()
            engine = AVAudioEngine()
            engine.mainMixerNode.outputVolume = masterVolume
            registerEngineConfigObserver()
        }

        let devID = currentHardwareDeviceID()
        if devID == kAudioObjectUnknown {
            lastAudioError = "Nenhum dispositivo de saída de áudio ativo no macOS"
            emitAudioStateAsync()
            return false
        }

        if currentDeviceUID != "default" || tier == 0 {
            if let au = engine.outputNode.audioUnit {
                var curDev = AudioDeviceID(kAudioObjectUnknown)
                var size = UInt32(MemoryLayout<AudioDeviceID>.size)
                AudioUnitGetProperty(au, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &curDev, &size)
                if curDev != devID && (currentDeviceUID != "default" || curDev != kAudioObjectUnknown) {
                    var nextDev = devID
                    let err = AudioUnitSetProperty(
                        au,
                        kAudioOutputUnitProperty_CurrentDevice,
                        kAudioUnitScope_Global,
                        0,
                        &nextDev,
                        UInt32(MemoryLayout<AudioDeviceID>.size)
                    )
                    if err != noErr {
                        NSLog("WorkestraPiano AudioUnitSetProperty CurrentDevice status: %d", err)
                    }
                }
            }
        }

        let currentBuf = WorkestraNativeDSP.bufferFrameSize(forDevice: devID)
        if currentBuf != Int32(targetBufferFrames) {
            _ = WorkestraNativeDSP.setBufferFrameSize(Int32(targetBufferFrames), forDevice: devID)
        }

        let outFmt = engine.outputNode.outputFormat(forBus: 0)
        let hwChannels = max(1, Int(outFmt.channelCount))
        let devSR = WorkestraNativeDSP.sampleRate(forDevice: devID)
        let rawSR = (devSR > 0) ? devSR : (outFmt.sampleRate > 0 ? outFmt.sampleRate : 44100.0)
        let resolvedSR = (rawSR >= 44100.0 && rawSR <= 192000.0) ? rawSR : 44100.0
        let fmt = AVAudioFormat(standardFormatWithSampleRate: resolvedSR, channels: 2)!
        self.stereoFormat = fmt

        let useDiscrete = (tier == 0) && routeNeedsDiscreteMultiChannel(hwChannels: hwChannels)
        detachDiscreteNodes()

        for n in fixedNodes where n.engine === engine {
            engine.disconnectNodeOutput(n)
        }
        if let sn = sourceNode, sn.engine === engine {
            engine.disconnectNodeOutput(sn)
        }
        engine.disconnectNodeOutput(engine.mainMixerNode)

        if tier < 2 {
            for n in fixedNodes {
                attachIfNeeded(n)
            }
        } else {
            var minimalNodes: [AVAudioNode] = [
                pianoSamplerA, pianoSamplerB, pianoGainA, pianoGainB,
                stringsSamplerA, stringsSamplerB, stringsGainA, stringsGainB,
                synthSamplerA, synthSampleGain,
                padMixer, padPreviewPlayer, padTimbreSampler, padTimbreMixer
            ]
            minimalNodes.append(contentsOf: padPlayers)
            for n in minimalNodes {
                attachIfNeeded(n)
            }
        }

        let desiredSourceCh: AVAudioChannelCount = useDiscrete ? AVAudioChannelCount(min(32, hwChannels)) : 2
        let sourceFormat: AVAudioFormat = useDiscrete
            ? AVAudioFormat(
                standardFormatWithSampleRate: resolvedSR,
                channelLayout: AVAudioChannelLayout(layoutTag: kAudioChannelLayoutTag_DiscreteInOrder | UInt32(desiredSourceCh))!
              )
            : fmt

        let needNewSource = (sourceNode == nil)
            || (sourceNode?.engine !== engine)
            || (abs(resolvedSR - self.sampleRate) > 1.0)
            || (sourceNode?.outputFormat(forBus: 0).channelCount != desiredSourceCh)

        if needNewSource {
            if let old = sourceNode, old.engine === engine {
                engine.detach(old)
            }
            sourceNode = nil
            self.sampleRate = resolvedSR
            self.dsp.setSampleRate(resolvedSR)
            let dspRef = self.dsp!
            let sn = AVAudioSourceNode(format: sourceFormat) { [weak self] _, _, frameCount, audioBufferList -> OSStatus in
                let activeSR = self?.sampleRate ?? resolvedSR
                dspRef.renderAudioBufferList(audioBufferList, frameCount: Int32(frameCount), sampleRate: activeSR)
                return noErr
            }
            engine.attach(sn)
            self.sourceNode = sn
        }

        let maxFrameUnits: [AVAudioUnit] = tier >= 2
            ? [pianoSamplerA, pianoSamplerB, stringsSamplerA, stringsSamplerB, synthSamplerA, padTimbreSampler]
            : [
                pianoSamplerA, pianoSamplerB, pianoTimbreEQ,
                stringsSamplerA, stringsSamplerB, stringsFilterA, stringsFilterB,
                synthSamplerA, padTimbreSampler,
                masterEQ, delayUnit, reverbUnit
            ]
        for u in maxFrameUnits {
            configureMaxFrames(u, frames: 4096)
        }

        if tier >= 2 {
            // Tier 2: Minimal safe direct routing directly into mainMixerNode (no EQs, delay, reverb or tap)
            engine.connect(pianoSamplerA, to: pianoGainA, format: fmt)
            engine.connect(pianoSamplerB, to: pianoGainB, format: fmt)
            engine.connect(pianoGainA, to: engine.mainMixerNode, format: fmt)
            engine.connect(pianoGainB, to: engine.mainMixerNode, format: fmt)

            engine.connect(stringsSamplerA, to: stringsGainA, format: fmt)
            engine.connect(stringsSamplerB, to: stringsGainB, format: fmt)
            engine.connect(stringsGainA, to: engine.mainMixerNode, format: fmt)
            engine.connect(stringsGainB, to: engine.mainMixerNode, format: fmt)

            engine.connect(synthSamplerA, to: synthSampleGain, format: fmt)
            engine.connect(synthSampleGain, to: engine.mainMixerNode, format: fmt)

            for p in padPlayers {
                engine.connect(p, to: padMixer, format: fmt)
            }
            engine.connect(padPreviewPlayer, to: padMixer, format: fmt)
            padMixer.outputVolume = 0.9
            engine.connect(padMixer, to: engine.mainMixerNode, format: fmt)

            engine.connect(padTimbreSampler, to: padTimbreMixer, format: fmt)
            padTimbreMixer.outputVolume = 0.85
            engine.connect(padTimbreMixer, to: engine.mainMixerNode, format: fmt)

            if let sn = sourceNode {
                engine.connect(sn, to: engine.mainMixerNode, format: fmt)
            }
            engine.connect(engine.mainMixerNode, to: engine.outputNode, format: nil)
        } else if useDiscrete {
            // Discrete N-channel routing graph (Hardware > 2 channels with non-main routes)
            discreteGraphActive = true
            let routerDesc = WorkestraChannelRouterAU.componentDescription()
            let rPA = AVAudioUnitEffect(audioComponentDescription: routerDesc)
            let rPB = AVAudioUnitEffect(audioComponentDescription: routerDesc)
            let rSC = AVAudioUnitEffect(audioComponentDescription: routerDesc)
            let rSS = AVAudioUnitEffect(audioComponentDescription: routerDesc)
            let rMain = AVAudioUnitEffect(audioComponentDescription: routerDesc)
            let mMix = AVAudioMixerNode()

            self.routerPianoA = rPA
            self.routerPianoB = rPB
            self.routerSynthC = rSC
            self.routerSynthSample = rSS
            self.routerMainBus = rMain
            self.multiOutputMixer = mMix

            for n in [rPA, rPB, rSC, rSS, rMain, mMix] as [AVAudioNode] {
                engine.attach(n)
            }
            for u in [rPA, rPB, rSC, rSS, rMain] {
                configureMaxFrames(u, frames: 4096)
            }

            engine.connect(pianoSamplerA, to: pianoGainA, format: fmt)
            engine.connect(pianoGainA, to: rPA, format: fmt)
            engine.connect(rPA, to: mMix, format: sourceFormat)

            engine.connect(pianoSamplerB, to: pianoGainB, format: fmt)
            engine.connect(pianoGainB, to: rPB, format: fmt)
            engine.connect(rPB, to: mMix, format: sourceFormat)

            engine.connect(stringsSamplerA, to: stringsFilterA, format: fmt)
            engine.connect(stringsFilterA, to: stringsGainA, format: fmt)
            engine.connect(stringsSamplerB, to: stringsFilterB, format: fmt)
            engine.connect(stringsFilterB, to: stringsGainB, format: fmt)
            engine.connect(stringsGainA, to: stringsSectionMixer, format: fmt)
            engine.connect(stringsGainB, to: stringsSectionMixer, format: fmt)
            engine.connect(stringsSectionMixer, to: rSC, format: fmt)
            engine.connect(rSC, to: mMix, format: sourceFormat)

            engine.connect(synthSamplerA, to: synthSampleGain, format: fmt)
            engine.connect(synthSampleGain, to: rSS, format: fmt)
            engine.connect(rSS, to: mMix, format: sourceFormat)

            for p in padPlayers {
                engine.connect(p, to: padMixer, format: fmt)
            }
            engine.connect(padPreviewPlayer, to: padMixer, format: fmt)
            padMixer.outputVolume = 0.9
            engine.connect(padMixer, to: preFxBus, format: fmt)
            engine.connect(padTimbreSampler, to: padTimbreMixer, format: fmt)
            padTimbreMixer.outputVolume = 0.85
            engine.connect(padTimbreMixer, to: preFxBus, format: fmt)
            engine.connect(preFxBus, to: masterEQ, format: fmt)
            engine.connect(masterEQ, to: delayUnit, format: fmt)
            engine.connect(delayUnit, to: reverbUnit, format: fmt)
            engine.connect(reverbUnit, to: rMain, format: fmt)
            engine.connect(rMain, to: mMix, format: sourceFormat)

            if let sn = sourceNode {
                engine.connect(sn, to: mMix, format: sourceFormat)
            }
            mMix.outputVolume = masterVolume
            engine.connect(mMix, to: engine.outputNode, format: sourceFormat)
        } else {
            // Stereo CoreAudio Graph (Tier 0 = Full FX, Tier 1 = CoreAudio Direct Low-Latency Bypass FX)
            engine.connect(pianoSamplerA, to: pianoGainA, format: fmt)
            engine.connect(pianoSamplerB, to: pianoGainB, format: fmt)
            engine.connect(pianoGainA, to: pianoSectionMixer, format: fmt)
            engine.connect(pianoGainB, to: pianoSectionMixer, format: fmt)
            engine.connect(pianoSectionMixer, to: pianoTimbreEQ, format: fmt)
            engine.connect(pianoTimbreEQ, to: preFxBus, format: fmt)

            engine.connect(stringsSamplerA, to: stringsFilterA, format: fmt)
            engine.connect(stringsFilterA, to: stringsGainA, format: fmt)
            engine.connect(stringsSamplerB, to: stringsFilterB, format: fmt)
            engine.connect(stringsFilterB, to: stringsGainB, format: fmt)
            engine.connect(stringsGainA, to: stringsSectionMixer, format: fmt)
            engine.connect(stringsGainB, to: stringsSectionMixer, format: fmt)
            engine.connect(stringsSectionMixer, to: preFxBus, format: fmt)

            engine.connect(synthSamplerA, to: synthSampleGain, format: fmt)
            engine.connect(synthSampleGain, to: preFxBus, format: fmt)
            for p in padPlayers {
                engine.connect(p, to: padMixer, format: fmt)
            }
            engine.connect(padPreviewPlayer, to: padMixer, format: fmt)
            padMixer.outputVolume = 0.9
            engine.connect(padMixer, to: preFxBus, format: fmt)

            engine.connect(padTimbreSampler, to: padTimbreMixer, format: fmt)
            padTimbreMixer.outputVolume = 0.85
            engine.connect(padTimbreMixer, to: preFxBus, format: fmt)

            if let sn = sourceNode {
                engine.connect(sn, to: preFxBus, format: fmt)
            }

            if tier == 1 {
                engine.connect(preFxBus, to: engine.mainMixerNode, format: fmt)
            } else {
                engine.connect(preFxBus, to: masterEQ, format: fmt)
                engine.connect(masterEQ, to: delayUnit, format: fmt)
                engine.connect(delayUnit, to: reverbUnit, format: fmt)
                engine.connect(reverbUnit, to: engine.mainMixerNode, format: fmt)
            }
            engine.connect(engine.mainMixerNode, to: engine.outputNode, format: nil)

            preFxBus.installTap(onBus: 0, bufferSize: 1024, format: fmt) { [weak self] buffer, _ in
                guard let self = self else { return }
                let now = CFAbsoluteTimeGetCurrent()
                if now - self.lastMeterSent < 0.09 { return }
                self.lastMeterSent = now

                let frames = Int(buffer.frameLength)
                var peak: Float = 0.0
                if let chData = buffer.floatChannelData {
                    let chCount = Int(buffer.format.channelCount)
                    for c in 0..<chCount {
                        let samples = chData[c]
                        var i = 0
                        while i < frames {
                            let v = abs(samples[i])
                            if v > peak { peak = v }
                            i += 16
                        }
                    }
                }
                peak *= self.engine.mainMixerNode.outputVolume
                let dspPeak = self.dsp.consumeMeterPeak() * self.engine.mainMixerNode.outputVolume
                let finalPeak = max(peak, dspPeak)
                if finalPeak < 0.001 {
                    if self.lastMeterWasZero { return }
                    self.lastMeterWasZero = true
                    DispatchQueue.main.async {
                        self.emitEvent("meter", ["peak": Float(0.0)])
                    }
                    return
                }
                self.lastMeterWasZero = false
                DispatchQueue.main.async {
                    self.emitEvent("meter", ["peak": finalPeak])
                }
            }
            meterTapInstalled = true
        }

        engine.mainMixerNode.outputVolume = masterVolume
        syncRoutingToNodesAndDSP(hwChannels: hwChannels)

        do {
            engine.prepare()
            try engine.start()
            lastAudioError = nil
            graphTier = tier
            reapplyLoadedSamplers()
            return true
        } catch {
            lastAudioError = "Tier \(tier): \(error.localizedDescription)"
            NSLog("WorkestraPiano CoreAudio start error (tier %d): %@", tier, error.localizedDescription)
            if meterTapInstalled {
                preFxBus.removeTap(onBus: 0)
                meterTapInstalled = false
            }
            if useDiscrete {
                detachDiscreteNodes()
                lastAudioWarning = "Modo multicanal discreto rejeitado pelo driver (\(error.localizedDescription)); operando em estéreo 1+2."
                return connectAndStartAudioGraph(tier: 1)
            }
            if tier < 2 {
                engine.stop()
                engine.reset()
                return connectAndStartAudioGraph(tier: tier + 1)
            }
            emitAudioStateAsync()
            return false
        }
    }

    private func reapplyLoadedSamplers() {
        for (key, st) in samplerStates {
            guard let url = st.url, FileManager.default.fileExists(atPath: url.path) else { continue }
            let parts = key.split(separator: ":")
            guard parts.count == 2 else { continue }
            let sec = String(parts[0])
            let layer = String(parts[1])
            guard let sampler = samplerNode(section: sec, layer: layer) else { continue }
            let bankMSB: UInt8 = (st.bank == 128) ? UInt8(kAUSampler_DefaultPercussionBankMSB) : UInt8(kAUSampler_DefaultMelodicBankMSB)
            let bankLSB: UInt8 = UInt8(max(0, min(127, st.bank & 0x7F)))
            let prog: UInt8 = UInt8(max(0, min(127, st.preset & 0x7F)))
            do {
                try sampler.loadSoundBankInstrument(at: url, program: prog, bankMSB: bankMSB, bankLSB: bankLSB)
            } catch {
                do {
                    try sampler.loadSoundBankInstrument(at: url, program: 0, bankMSB: UInt8(kAUSampler_DefaultMelodicBankMSB), bankLSB: 0)
                } catch {
                    lastAudioError = "SF2 \(sec):\(layer) falhou: \(error.localizedDescription)"
                    NSLog("WorkestraPiano reapplyLoadedSamplers error (%@:%@): %@", sec, layer, error.localizedDescription)
                }
            }
        }
    }

    private func setupHardwareListeners() {
        registerEngineConfigObserver()

        var addrOut = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDefaultOutputDevice,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let outBlock: AudioObjectPropertyListenerBlock = { [weak self] _, _ in
            guard let self = self else { return }
            if self.currentDeviceUID == "default" {
                self.scheduleGraphRebuild(reason: "DefaultOutputDeviceChanged")
            } else {
                self.emitAudioStateAsync()
            }
        }
        self.defaultDeviceListenerBlock = outBlock
        AudioObjectAddPropertyListenerBlock(AudioObjectID(kAudioObjectSystemObject), &addrOut, audioQueue, outBlock)

        var addrIn = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDefaultInputDevice,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let inBlock: AudioObjectPropertyListenerBlock = { [weak self] _, _ in
            guard let self = self else { return }
            self.emitAudioStateAsync()
        }
        self.defaultInputListenerBlock = inBlock
        AudioObjectAddPropertyListenerBlock(AudioObjectID(kAudioObjectSystemObject), &addrIn, audioQueue, inBlock)

        var addrDevs = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDevices,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let devsBlock: AudioObjectPropertyListenerBlock = { [weak self] _, _ in
            guard let self = self else { return }
            self.handleCoreAudioDeviceListChange()
        }
        self.devicesListenerBlock = devsBlock
        AudioObjectAddPropertyListenerBlock(AudioObjectID(kAudioObjectSystemObject), &addrDevs, audioQueue, devsBlock)
    }

    private func handleCoreAudioDeviceListChange() {
        var needsRebuild = false
        if let missingOut = savedMissingOutputUID, WorkestraNativeDSP.deviceExists(forUID: missingOut, isInput: false) {
            currentDeviceUID = missingOut
            savedMissingOutputUID = nil
            lastAudioWarning = "Dispositivo de saída reconectado e restaurado automaticamente."
            needsRebuild = true
        } else if currentDeviceUID != "default" && !WorkestraNativeDSP.deviceExists(forUID: currentDeviceUID, isInput: false) {
            savedMissingOutputUID = currentDeviceUID
            currentDeviceUID = "default"
            lastAudioWarning = "Interface de saída desconectada; usando Saída Padrão do macOS."
            needsRebuild = true
        }

        if let missingIn = savedMissingInputUID, WorkestraNativeDSP.deviceExists(forUID: missingIn, isInput: true) {
            currentInputDeviceUID = missingIn
            savedMissingInputUID = nil
        } else if currentInputDeviceUID != "default" && currentInputDeviceUID != "none" && !WorkestraNativeDSP.deviceExists(forUID: currentInputDeviceUID, isInput: true) {
            savedMissingInputUID = currentInputDeviceUID
            currentInputDeviceUID = "default"
            if lastAudioWarning == nil {
                lastAudioWarning = "Dispositivo de entrada desconectado; usando Entrada Padrão."
            }
        }

        if needsRebuild {
            scheduleGraphRebuild(reason: "AudioHardwareDevicesChanged")
        } else {
            emitAudioStateAsync()
        }
    }

    private func scheduleGraphRebuild(reason: String) {
        audioQueue.async {
            if self.isRebuildingGraph { return }
            if CFAbsoluteTimeGetCurrent() - self.lastRebuildAt < 0.75 && self.engine.isRunning { return }
            self.pendingReconfigWorkItem?.cancel()
            let item = DispatchWorkItem { [weak self] in
                guard let self = self else { return }
                NSLog("WorkestraPiano CoreAudio rebuild (\(reason))")
                let preferredTier = self.audioDriverMode == "coreaudio-direct" ? 1 : 0
                self.connectAndStartAudioGraph(tier: preferredTier)
                self.emitAudioStateAsync()
            }
            self.pendingReconfigWorkItem = item
            self.audioQueue.asyncAfter(deadline: .now() + 0.25, execute: item)
        }
    }

    private func emitAudioStateAsync() {
        let snap = getAudioMidiStateSnapshot()
        DispatchQueue.main.async {
            self.emitEvent("audioState", snap)
        }
    }

    private func startCpuMonitor() {
        cpuTimer?.cancel()
        let timer = DispatchSource.makeTimerSource(queue: cpuQueue)
        timer.schedule(deadline: .now() + 0.3, repeating: 0.5, leeway: .milliseconds(100))
        timer.setEventHandler { [weak self] in
            guard let self = self, let dsp = self.dsp else { return }
            let raw = Double(dsp.consumeCpuLoad())
            let alpha = raw > self.smoothedCpuLoad ? 0.5 : 0.25
            self.smoothedCpuLoad = self.smoothedCpuLoad * (1.0 - alpha) + raw * alpha
            let pct = max(0, min(100, Int(self.smoothedCpuLoad.rounded())))
            if pct != self.lastCpuSentPercent {
                self.lastCpuSentPercent = pct
                DispatchQueue.main.async {
                    self.emitEvent("cpuLoad", ["percent": pct])
                }
            }
        }
        self.cpuTimer = timer
        timer.resume()
    }

    private func configureEQDefaults() {
        // Piano timbre (bypass flat initially)
        let tb = pianoTimbreEQ.bands[0]
        tb.filterType = .parametric
        tb.frequency = 1000
        tb.gain = 0
        tb.bypass = true
        pianoTimbreEQ.bypass = true

        // Strings A & B lowpass filters (bypassed when fully open)
        for eq in [stringsFilterA, stringsFilterB] {
            let b = eq.bands[0]
            b.filterType = .lowPass
            b.frequency = 20000
            b.bandwidth = 0.7
            b.bypass = false
            eq.bypass = true
        }

        // Master 3-band EQ (bypassed when flat)
        let low = masterEQ.bands[0]
        low.filterType = .lowShelf
        low.frequency = 180
        low.gain = 0
        low.bypass = false

        let mid = masterEQ.bands[1]
        mid.filterType = .parametric
        mid.frequency = 1200
        mid.bandwidth = 1.0
        mid.gain = 0
        mid.bypass = false

        let high = masterEQ.bands[2]
        high.filterType = .highShelf
        high.frequency = 4500
        high.gain = 0
        high.bypass = false
        masterEQ.bypass = true
    }

    @discardableResult
    private func ensureAudioEngineRunning() -> Bool {
        if engine.isRunning { return true }
        do {
            engine.prepare()
            try engine.start()
            lastAudioError = nil
            return true
        } catch {
            NSLog("WorkestraPiano quick start failed, rebuilding graph: %@", error.localizedDescription)
            let ok = connectAndStartAudioGraph(tier: 1)
            emitAudioStateAsync()
            return ok
        }
    }

    // MARK: - CoreAudio Devices & Hardware Buffer

    private func currentHardwareDeviceID() -> AudioDeviceID {
        let uid: String? = (currentDeviceUID == "default") ? nil : currentDeviceUID
        return AudioDeviceID(WorkestraNativeDSP.deviceID(forUID: uid))
    }

    private func currentInputHardwareDeviceID() -> AudioDeviceID {
        if currentInputDeviceUID == "none" {
            return AudioDeviceID(kAudioObjectUnknown)
        }
        let uid: String? = (currentInputDeviceUID == "default") ? nil : currentInputDeviceUID
        return AudioDeviceID(WorkestraNativeDSP.inputDeviceID(forUID: uid))
    }

    private func getAudioMidiStateSnapshot() -> [String: Any] {
        let devID = currentHardwareDeviceID()
        let inDevID = currentInputHardwareDeviceID()
        let devName = WorkestraNativeDSP.deviceName(forDevice: devID)
        let inDevName = currentInputDeviceUID == "none" ? "Nenhuma" : WorkestraNativeDSP.deviceName(forDevice: inDevID)
        let outFmt = engine.outputNode.outputFormat(forBus: 0)
        let outSR = outFmt.sampleRate
        let devSR = WorkestraNativeDSP.sampleRate(forDevice: devID)
        let candidateSR = (devSR.isFinite && devSR > 0) ? devSR : (outSR.isFinite && outSR > 0 ? outSR : 44100.0)
        let sr = (candidateSR.isFinite && candidateSR > 0) ? candidateSR : 44100.0
        let buf = max(32, Int(WorkestraNativeDSP.bufferFrameSize(forDevice: devID)))
        let latencyMs = (Double(buf) / sr) * 1000.0

        let outDevices = WorkestraNativeDSP.listOutputDevices()
        let inDevices = WorkestraNativeDSP.listInputDevices()
        let outChannels = WorkestraNativeDSP.channels(forDevice: devID, isInput: false)
        let inChannels = currentInputDeviceUID == "none" ? [] : WorkestraNativeDSP.channels(forDevice: inDevID, isInput: true)
        let supportedRates = WorkestraNativeDSP.supportedSampleRates(forDevice: devID).map { $0.intValue }
        let supportedBuffers = WorkestraNativeDSP.supportedBufferSizes(forDevice: devID).map { $0.intValue }
        let devStatus = WorkestraNativeDSP.deviceStatus(forDevice: devID, isInput: false)
        let hwOutCh = max(Int(outFmt.channelCount), outChannels.count)

        let activeOutIdx: [Int]
        if let list = activeOutputChannels {
            let valid = list.filter { $0 >= 0 && $0 < hwOutCh }
            activeOutIdx = valid
        } else {
            activeOutIdx = Array(0..<hwOutCh)
        }

        let hwInCh = inChannels.count
        let activeInIdx: [Int]
        if let list = activeInputChannels {
            activeInIdx = list.filter { $0 >= 0 && $0 < hwInCh }
        } else {
            activeInIdx = Array(0..<hwInCh)
        }

        var routingFallbacks: [String: String] = [:]
        for (inst, spec) in instrumentRouting {
            let parsed = parseRoute(spec, hwChannels: hwOutCh)
            if parsed.fallbackToMain {
                routingFallbacks[inst] = "main"
            }
        }

        let (inputs, outputs) = listMidiEndpoints()
        let btDevices = listBluetoothMidiDevices()

        let hogApp = (devStatus["hogApp"] as? String) ?? ""
        var warning = lastAudioWarning ?? ""
        if warning.isEmpty && !hogApp.isEmpty {
            warning = "Dispositivo em uso exclusivo por \(hogApp). Feche o outro aplicativo ou clique em Reset Device."
        }

        stateLock.lock()
        let midiErr = lastMidiError ?? ""
        let packets = midiPacketsReceived
        let connCount = midiConnectedCount
        let proto = midiProtocolMode
        let learnActive = midiLearnActive
        let learnArmed = midiLearnArmed
        stateLock.unlock()

        return [
            "driverMode": audioDriverMode,
            "sampleRate": sr,
            "bufferSamples": buf,
            "latencyMs": latencyMs.isFinite ? latencyMs : 5.8,
            "running": engine.isRunning,
            "graphTier": graphTier,
            "discreteGraphActive": discreteGraphActive,
            "activeDeviceName": devName,
            "activeInputDeviceName": inDevName,
            "selectedOutputId": savedMissingOutputUID ?? currentDeviceUID,
            "selectedInputId": savedMissingInputUID ?? currentInputDeviceUID,
            "savedOutputMissing": savedMissingOutputUID != nil,
            "savedInputMissing": savedMissingInputUID != nil,
            "outputChannels": hwOutCh,
            "outputChannelList": outChannels,
            "inputChannelList": inChannels,
            "activeOutputChannels": activeOutIdx,
            "activeInputChannels": activeInIdx,
            "supportedSampleRates": supportedRates,
            "supportedBufferSizes": supportedBuffers,
            "sampleRateSettable": (devStatus["sampleRateSettable"] as? Bool) ?? true,
            "bufferSettable": (devStatus["bufferSettable"] as? Bool) ?? true,
            "exclusiveLockApp": hogApp,
            "configApp": (devStatus["configApp"] as? String) ?? "",
            "deviceAlive": (devStatus["alive"] as? Bool) ?? true,
            "transport": (devStatus["transport"] as? String) ?? "CoreAudio",
            "audioWarning": warning,
            "error": lastAudioError ?? "",
            "routing": instrumentRouting,
            "routingFallbacks": routingFallbacks,
            "midiError": midiErr,
            "midiClientReady": midiClient != 0,
            "midiInputPortReady": midiInputPort != 0,
            "midiSourcesCount": MIDIGetNumberOfSources(),
            "midiConnectedCount": connCount,
            "midiPacketsReceived": packets,
            "midiProtocol": proto,
            "midiLearnActive": learnActive,
            "midiLearnArmed": learnArmed,
            "audioDevices": outDevices,
            "audioInputDevices": inDevices,
            "midiInputs": inputs,
            "midiOutputs": outputs,
            "bluetoothMidiDevices": btDevices
        ]
    }

    func emitCurrentStatesToWebUI() {
        audioQueue.async {
            if !self.engine.isRunning {
                let tier = self.audioDriverMode == "coreaudio-direct" ? 1 : 0
                _ = self.connectAndStartAudioGraph(tier: tier)
            }
            let audioSnap = self.getAudioMidiStateSnapshot()
            DispatchQueue.main.async {
                self.emitEvent("audioState", audioSnap)
            }
        }
        midiQueue.async {
            self.reconnectAllMidiSources()
            let (inputs, outputs) = self.listMidiEndpoints()
            let bt = self.listBluetoothMidiDevices()
            self.stateLock.lock()
            let midiErr = self.lastMidiError ?? ""
            let packets = self.midiPacketsReceived
            let connCount = self.midiConnectedCount
            let proto = self.midiProtocolMode
            self.stateLock.unlock()
            DispatchQueue.main.async {
                self.emitEvent("midiDevices", [
                    "inputs": inputs,
                    "outputs": outputs,
                    "bluetoothMidiDevices": bt,
                    "midiError": midiErr,
                    "midiClientReady": self.midiClient != 0,
                    "midiInputPortReady": self.midiInputPort != 0,
                    "midiSourcesCount": MIDIGetNumberOfSources(),
                    "midiConnectedCount": connCount,
                    "midiPacketsReceived": packets,
                    "midiProtocol": proto
                ])
            }
        }
    }

    func getAudioMidiState() -> [String: Any] {
        cpuQueue.async { [weak self] in
            guard let self = self else { return }
            let pct = max(0, min(100, Int(self.smoothedCpuLoad.rounded())))
            DispatchQueue.main.async {
                self.emitEvent("cpuLoad", ["percent": pct])
            }
        }
        ensureCoreMIDIReadyOnMain()
        midiQueue.sync {
            reconnectAllMidiSources()
        }
        return audioQueue.sync {
            return getAudioMidiStateSnapshot()
        }
    }

    func rescanMidi() -> [String: Any] {
        ensureCoreMIDIReadyOnMain(forceReinitIfBroken: true)
        var shouldRestart = false
        midiQueue.sync {
            if midiInputPort != 0 {
                for (ep, _) in connectedSources {
                    MIDIPortDisconnectSource(midiInputPort, ep)
                }
                connectedSources.removeAll()
            }
            reconnectAllMidiSources()
            if MIDIGetNumberOfSources() == 0 {
                shouldRestart = true
            }
        }
        if shouldRestart {
            MIDIRestart()
            midiQueue.asyncAfter(deadline: .now() + 0.7) { [weak self] in
                guard let self = self else { return }
                self.reconnectAllMidiSources()
                let (inputs, outputs) = self.listMidiEndpoints()
                let bt = self.listBluetoothMidiDevices()
                DispatchQueue.main.async {
                    self.emitEvent("midiDevices", [
                        "inputs": inputs,
                        "outputs": outputs,
                        "bluetoothMidiDevices": bt
                    ])
                }
            }
        }
        return audioQueue.sync {
            return getAudioMidiStateSnapshot()
        }
    }

    func setAudioDriver(_ mode: String) -> [String: Any] {
        return audioQueue.sync {
            let normalized = (mode == "coreaudio-direct") ? "coreaudio-direct" : "coreaudio"
            if normalized != audioDriverMode || !engine.isRunning {
                audioDriverMode = normalized
                lastAudioWarning = nil
                connectAndStartAudioGraph(tier: normalized == "coreaudio-direct" ? 1 : 0)
            }
            return getAudioMidiStateSnapshot()
        }
    }

    func setAudioDevice(uid: String) -> [String: Any] {
        return audioQueue.sync {
            let nextUID = uid.isEmpty ? "default" : uid
            lastAudioWarning = nil
            if nextUID != "default" && !WorkestraNativeDSP.deviceExists(forUID: nextUID, isInput: false) {
                savedMissingOutputUID = nextUID
                currentDeviceUID = "default"
                lastAudioWarning = "Dispositivo de saída salvo não está conectado. Usando Saída Padrão do macOS."
                connectAndStartAudioGraph(tier: audioDriverMode == "coreaudio-direct" ? 1 : 0)
                return getAudioMidiStateSnapshot()
            }
            savedMissingOutputUID = nil
            if nextUID != currentDeviceUID || !engine.isRunning {
                currentDeviceUID = nextUID
                connectAndStartAudioGraph(tier: audioDriverMode == "coreaudio-direct" ? 1 : 0)
            }
            return getAudioMidiStateSnapshot()
        }
    }

    func setAudioInputDevice(uid: String) -> [String: Any] {
        return audioQueue.sync {
            let nextUID = uid.isEmpty ? "default" : uid
            if nextUID != "default" && nextUID != "none" && !WorkestraNativeDSP.deviceExists(forUID: nextUID, isInput: true) {
                savedMissingInputUID = nextUID
                currentInputDeviceUID = "default"
                lastAudioWarning = "Dispositivo de entrada salvo não está conectado. Usando Entrada Padrão."
                return getAudioMidiStateSnapshot()
            }
            savedMissingInputUID = nil
            currentInputDeviceUID = nextUID
            lastAudioWarning = nil
            return getAudioMidiStateSnapshot()
        }
    }

    func setAudioChannels(outputIndices: [Int]?, inputIndices: [Int]?) -> [String: Any] {
        return audioQueue.sync {
            if let outList = outputIndices {
                activeOutputChannels = outList
            }
            if let inList = inputIndices {
                activeInputChannels = inList
            }
            let outFmt = engine.outputNode.outputFormat(forBus: 0)
            let hwCh = max(1, Int(outFmt.channelCount))
            syncRoutingToNodesAndDSP(hwChannels: hwCh)
            return getAudioMidiStateSnapshot()
        }
    }

    func setAudioRouting(_ nextMap: [String: String]) -> [String: Any] {
        return audioQueue.sync {
            let validKeys = ["organ", "rotary", "pianoA", "pianoB", "synthA", "synthB", "synthC"]
            for k in validKeys {
                if let val = nextMap[k], !val.isEmpty {
                    instrumentRouting[k] = val
                }
            }
            let outFmt = engine.outputNode.outputFormat(forBus: 0)
            let hwCh = max(1, Int(outFmt.channelCount))
            let needsDiscrete = routeNeedsDiscreteMultiChannel(hwChannels: hwCh)
            if needsDiscrete != discreteGraphActive {
                connectAndStartAudioGraph(tier: audioDriverMode == "coreaudio-direct" ? 1 : 0)
            } else {
                syncRoutingToNodesAndDSP(hwChannels: hwCh)
            }
            return getAudioMidiStateSnapshot()
        }
    }

    func setSampleRate(_ sr: Double) -> [String: Any] {
        return audioQueue.sync {
            let devID = currentHardwareDeviceID()
            let status = WorkestraNativeDSP.deviceStatus(forDevice: devID, isInput: false)
            let settable = (status["sampleRateSettable"] as? Bool) ?? true
            let hogApp = (status["hogApp"] as? String) ?? ""
            let prev = WorkestraNativeDSP.sampleRate(forDevice: devID)
            let actual = WorkestraNativeDSP.setSampleRate(sr, forDevice: devID)

            if abs(actual - sr) > 1.0 {
                if !hogApp.isEmpty {
                    lastAudioWarning = "Não foi possível alterar Sample Rate para \(Int(sr)) Hz: dispositivo bloqueado por \(hogApp)."
                } else if !settable {
                    lastAudioWarning = "Este dispositivo não permite alterar o Sample Rate via software (fixo em \(Int(actual)) Hz)."
                } else {
                    lastAudioWarning = "O hardware ajustou o Sample Rate para \(Int(actual)) Hz (frequência \(Int(sr)) Hz não aceita)."
                }
            } else {
                lastAudioWarning = nil
            }

            if abs(actual - prev) > 1.0 || abs(actual - sampleRate) > 1.0 || !engine.isRunning {
                connectAndStartAudioGraph(tier: audioDriverMode == "coreaudio-direct" ? 1 : 0)
            }
            return getAudioMidiStateSnapshot()
        }
    }

    func setBufferSamples(_ samples: Int) -> [String: Any] {
        return audioQueue.sync {
            let clamped = max(32, min(4096, samples))
            let devID = currentHardwareDeviceID()
            let status = WorkestraNativeDSP.deviceStatus(forDevice: devID, isInput: false)
            let settable = (status["bufferSettable"] as? Bool) ?? true
            let hogApp = (status["hogApp"] as? String) ?? ""
            let prev = Int(WorkestraNativeDSP.bufferFrameSize(forDevice: devID))
            targetBufferFrames = clamped
            let actual = Int(WorkestraNativeDSP.setBufferFrameSize(Int32(targetBufferFrames), forDevice: devID))
            if actual != clamped {
                if !hogApp.isEmpty {
                    lastAudioWarning = "Buffer em uso exclusivo por \(hogApp) (\(actual) samples)."
                } else if !settable {
                    lastAudioWarning = "O driver não permite alterar o tamanho de buffer (fixo em \(actual) samples)."
                } else {
                    lastAudioWarning = "Buffer limitado pelo hardware em \(actual) samples."
                }
            } else {
                lastAudioWarning = nil
            }
            if actual != prev || !engine.isRunning {
                connectAndStartAudioGraph(tier: audioDriverMode == "coreaudio-direct" ? 1 : 0)
            }
            return getAudioMidiStateSnapshot()
        }
    }

    func restartAudioEngine() -> [String: Any] {
        return audioQueue.sync {
            lastAudioWarning = nil
            engine.stop()
            engine.reset()
            connectAndStartAudioGraph(tier: audioDriverMode == "coreaudio-direct" ? 1 : 0)
            return getAudioMidiStateSnapshot()
        }
    }

    func resetAudioDevice() -> [String: Any] {
        return audioQueue.sync {
            lastAudioWarning = nil
            lastAudioError = nil
            if meterTapInstalled {
                preFxBus.removeTap(onBus: 0)
                meterTapInstalled = false
            }
            engine.stop()
            engine.reset()
            detachAllFromCurrentEngine()
            engine = AVAudioEngine()
            registerEngineConfigObserver()
            let preferredTier = audioDriverMode == "coreaudio-direct" ? 1 : 0
            connectAndStartAudioGraph(tier: preferredTier)
            return getAudioMidiStateSnapshot()
        }
    }

    // MARK: - CoreMIDI

    private func ensureCoreMIDIReadyOnMain(forceReinitIfBroken: Bool = false) {
        let needsSetup = (midiClient == 0 || midiInputPort == 0)
        guard needsSetup || forceReinitIfBroken else { return }
        if !needsSetup { return }
        if Thread.isMainThread {
            setupCoreMIDI()
        } else {
            DispatchQueue.main.sync {
                if self.midiClient == 0 || self.midiInputPort == 0 {
                    self.setupCoreMIDI()
                }
            }
        }
    }

    private func setupCoreMIDI() {
        var status: OSStatus = noErr
        if midiClient == 0 {
            status = MIDIClientCreateWithBlock("WorkestraPiano" as CFString, &midiClient) { [weak self] _ in
                guard let self = self else { return }
                self.midiQueue.async {
                    self.reconnectAllMidiSources()
                    let (inputs, outputs) = self.listMidiEndpoints()
                    self.stateLock.lock()
                    let midiErr = self.lastMidiError ?? ""
                    let packets = self.midiPacketsReceived
                    let proto = self.midiProtocolMode
                    self.stateLock.unlock()
                    DispatchQueue.main.async {
                        self.emitEvent("midiDevices", [
                            "inputs": inputs,
                            "outputs": outputs,
                            "midiError": midiErr,
                            "midiClientReady": self.midiClient != 0,
                            "midiInputPortReady": self.midiInputPort != 0,
                            "midiSourcesCount": MIDIGetNumberOfSources(),
                            "midiConnectedCount": self.connectedSources.count,
                            "midiPacketsReceived": packets,
                            "midiProtocol": proto,
                            "notice": "Dispositivos CoreMIDI atualizados"
                        ])
                    }
                }
            }
            guard status == noErr, midiClient != 0 else {
                stateLock.lock()
                lastMidiError = "MIDIClientCreateWithBlock falhou (\(status))"
                midiProtocolMode = "client-error-\(status)"
                stateLock.unlock()
                NSLog("WorkestraPiano CoreMIDI client error: %d", status)
                return
            }
        }

        if midiInputPort == 0 {
            status = MIDIInputPortCreateWithProtocol(
                midiClient,
                "WorkestraInput" as CFString,
                ._1_0,
                &midiInputPort
            ) { [weak self] eventList, srcConnRefCon in
                guard let self = self else { return }
                let srcUid: Int32 = srcConnRefCon != nil
                    ? Int32(bitPattern: UInt32(truncatingIfNeeded: UInt(bitPattern: srcConnRefCon)))
                    : 0
                self.handleMIDIEventList(eventList, sourceUID: srcUid)
            }

            if status == noErr && midiInputPort != 0 {
                stateLock.lock()
                lastMidiError = nil
                midiProtocolMode = "ump-1.0"
                stateLock.unlock()
            } else {
                NSLog("WorkestraPiano MIDIInputPortCreateWithProtocol error (%d), falling back to legacy port", status)
                midiInputPort = 0
                let legacyStatus = MIDIInputPortCreateWithBlock(
                    midiClient,
                    "WorkestraInput" as CFString,
                    &midiInputPort
                ) { [weak self] packetList, srcConnRefCon in
                    guard let self = self else { return }
                    let srcUid: Int32 = srcConnRefCon != nil
                        ? Int32(bitPattern: UInt32(truncatingIfNeeded: UInt(bitPattern: srcConnRefCon)))
                        : 0
                    self.handleMIDIPacketList(packetList, sourceUID: srcUid)
                }
                if legacyStatus == noErr && midiInputPort != 0 {
                    stateLock.lock()
                    lastMidiError = nil
                    midiProtocolMode = "legacy-1.0"
                    stateLock.unlock()
                } else {
                    stateLock.lock()
                    lastMidiError = "MIDIInputPortCreate falhou (UMP:\(status), Legacy:\(legacyStatus))"
                    midiProtocolMode = "port-error-\(legacyStatus)"
                    stateLock.unlock()
                    NSLog("WorkestraPiano CoreMIDI input port error: %d", legacyStatus)
                    return
                }
            }
        }

        if midiOutputPort == 0 {
            MIDIOutputPortCreate(midiClient, "WorkestraOutput" as CFString, &midiOutputPort)
        }

        midiQueue.async { [weak self] in
            guard let self = self else { return }
            self.reconnectAllMidiSources()
        }

        // Delayed sweeps in case MIDIServer / USB controllers finish enumeration asynchronously after launch
        for delay in [0.8, 2.4] {
            midiQueue.asyncAfter(deadline: .now() + delay) { [weak self] in
                guard let self = self else { return }
                self.reconnectAllMidiSources()
                let (inputs, outputs) = self.listMidiEndpoints()
                self.stateLock.lock()
                let midiErr = self.lastMidiError ?? ""
                let packets = self.midiPacketsReceived
                let proto = self.midiProtocolMode
                self.stateLock.unlock()
                DispatchQueue.main.async {
                    self.emitEvent("midiDevices", [
                        "inputs": inputs,
                        "outputs": outputs,
                        "midiError": midiErr,
                        "midiClientReady": self.midiClient != 0,
                        "midiInputPortReady": self.midiInputPort != 0,
                        "midiSourcesCount": MIDIGetNumberOfSources(),
                        "midiConnectedCount": self.connectedSources.count,
                        "midiPacketsReceived": packets,
                        "midiProtocol": proto
                    ])
                }
            }
        }
    }

    private func effectiveUID(for ep: MIDIEndpointRef) -> MIDIUniqueID {
        var uid: MIDIUniqueID = 0
        let err = MIDIObjectGetIntegerProperty(ep, kMIDIPropertyUniqueID, &uid)
        if err != noErr || uid == 0 {
            let fallback = Int32(bitPattern: UInt32(ep))
            return fallback == 0 ? 1 : fallback
        }
        return uid
    }

    private func reconnectAllMidiSources() {
        guard midiInputPort != 0 else { return }
        let count = MIDIGetNumberOfSources()
        var currentEndpoints = Set<MIDIEndpointRef>()
        for i in 0..<count {
            let src = MIDIGetSource(i)
            guard src != 0 else { continue }
            currentEndpoints.insert(src)
            let uid = effectiveUID(for: src)
            if connectedSources[src] != uid {
                if connectedSources[src] != nil {
                    MIDIPortDisconnectSource(midiInputPort, src)
                }
                let refCon = UnsafeMutableRawPointer(bitPattern: UInt(UInt32(bitPattern: uid)))
                let connStatus = MIDIPortConnectSource(midiInputPort, src, refCon)
                if connStatus == noErr {
                    connectedSources[src] = uid
                } else {
                    stateLock.lock()
                    lastMidiError = "MIDIPortConnectSource erro \(connStatus)"
                    stateLock.unlock()
                    NSLog("WorkestraPiano MIDIPortConnectSource failed for endpoint %u: %d", src, connStatus)
                }
            }
        }
        for (ep, _) in connectedSources where !currentEndpoints.contains(ep) {
            MIDIPortDisconnectSource(midiInputPort, ep)
            connectedSources.removeValue(forKey: ep)
        }
        stateLock.lock()
        midiConnectedCount = connectedSources.count
        stateLock.unlock()
    }

    private func midiStringProperty(_ obj: MIDIObjectRef, _ prop: CFString) -> String? {
        var cfStr: Unmanaged<CFString>?
        guard MIDIObjectGetStringProperty(obj, prop, &cfStr) == noErr,
              let str = cfStr?.takeRetainedValue() as String? else {
            return nil
        }
        let trimmed = str.trimmingCharacters(in: .whitespacesAndNewlines)
        return trimmed.isEmpty ? nil : trimmed
    }

    private func listMidiEndpoints() -> ([[String: String]], [[String: String]]) {
        var inputs: [[String: String]] = []
        let inCount = MIDIGetNumberOfSources()
        for i in 0..<inCount {
            let ep = MIDIGetSource(i)
            if ep != 0 {
                inputs.append(endpointInfo(ep, fallback: "MIDI Input \(i + 1)"))
            }
        }
        var outputs: [[String: String]] = []
        let outCount = MIDIGetNumberOfDestinations()
        for i in 0..<outCount {
            let ep = MIDIGetDestination(i)
            if ep != 0 {
                outputs.append(endpointInfo(ep, fallback: "MIDI Output \(i + 1)"))
            }
        }
        return (inputs, outputs)
    }

    private func endpointInfo(_ ep: MIDIEndpointRef, fallback: String) -> [String: String] {
        var name = midiStringProperty(ep, kMIDIPropertyDisplayName)
            ?? midiStringProperty(ep, kMIDIPropertyName)

        if name == nil {
            var entity: MIDIEntityRef = 0
            if MIDIEndpointGetEntity(ep, &entity) == noErr, entity != 0 {
                name = midiStringProperty(entity, kMIDIPropertyDisplayName)
                    ?? midiStringProperty(entity, kMIDIPropertyName)
                if name == nil {
                    var dev: MIDIDeviceRef = 0
                    if MIDIEntityGetDevice(entity, &dev) == noErr, dev != 0 {
                        let mfr = midiStringProperty(dev, kMIDIPropertyManufacturer)
                        let mod = midiStringProperty(dev, kMIDIPropertyModel)
                        let devName = midiStringProperty(dev, kMIDIPropertyName)
                        if let devName = devName {
                            name = devName
                        } else if let mfr = mfr, let mod = mod {
                            name = "\(mfr) \(mod)"
                        } else {
                            name = mfr ?? mod
                        }
                    }
                }
            }
        }
        let uid = effectiveUID(for: ep)
        return ["id": "\(uid)", "name": name ?? fallback]
    }

    private func listBluetoothMidiDevices() -> [[String: Any]] {
        var out: [[String: Any]] = []
        var seen = Set<String>()
        let sourcesCount = MIDIGetNumberOfSources()
        let destCount = MIDIGetNumberOfDestinations()
        var endpoints: [MIDIEndpointRef] = []
        for i in 0..<sourcesCount { endpoints.append(MIDIGetSource(i)) }
        for i in 0..<destCount { endpoints.append(MIDIGetDestination(i)) }

        for ep in endpoints where ep != 0 {
            var isBLE = false
            var driverOwner = midiStringProperty(ep, kMIDIPropertyDriverOwner) ?? ""
            var entity: MIDIEntityRef = 0
            if driverOwner.isEmpty && MIDIEndpointGetEntity(ep, &entity) == noErr && entity != 0 {
                driverOwner = midiStringProperty(entity, kMIDIPropertyDriverOwner) ?? ""
                if driverOwner.isEmpty {
                    var dev: MIDIDeviceRef = 0
                    if MIDIEntityGetDevice(entity, &dev) == noErr && dev != 0 {
                        driverOwner = midiStringProperty(dev, kMIDIPropertyDriverOwner) ?? ""
                    }
                }
            }
            let info = endpointInfo(ep, fallback: "Bluetooth MIDI")
            let name = info["name"] ?? "Bluetooth MIDI"
            let lowOwner = driverOwner.lowercased()
            let lowName = name.lowercased()
            if lowOwner.contains("bluetooth") || lowOwner.contains("ble") || lowName.contains("bluetooth") || lowName.contains(" ble") {
                isBLE = true
            }
            guard isBLE else { continue }
            var offlineVal: Int32 = 0
            MIDIObjectGetIntegerProperty(ep, kMIDIPropertyOffline, &offlineVal)
            let uidKey = "\(name):\(info["id"] ?? "")"
            if !seen.contains(uidKey) {
                seen.insert(uidKey)
                out.append([
                    "id": info["id"] ?? "",
                    "name": name,
                    "connected": offlineVal == 0
                ])
            }
        }
        return out
    }

    @discardableResult
    func sendMidiOut(status: UInt8, data1: UInt8, data2: UInt8, targetOutputId: String? = nil) -> Bool {
        ensureCoreMIDIReadyOnMain()
        guard midiOutputPort != 0 else { return false }
        stateLock.lock()
        let chosenOut = targetOutputId ?? midiOutputId
        stateLock.unlock()
        guard chosenOut != "none", let targetUid = MIDIUniqueID(chosenOut) else {
            return false
        }
        var obj: MIDIObjectRef = 0
        var objType: MIDIObjectType = .other
        guard MIDIObjectFindByUniqueID(targetUid, &obj, &objType) == noErr, obj != 0 else {
            return false
        }

        let cmd = status & 0xF0
        let msgLen = (cmd == 0xC0 || cmd == 0xD0) ? 2 : 3
        let word: UInt32 = (0x2 << 28) | (0 << 24) | (UInt32(status) << 16) | (UInt32(data1 & 0x7F) << 8) | UInt32(msgLen == 3 ? (data2 & 0x7F) : 0)
        var eventList = MIDIEventList()
        let pkt = MIDIEventListInit(&eventList, ._1_0)
        var w = word
        _ = MIDIEventListAdd(&eventList, MemoryLayout<MIDIEventList>.size, pkt, 0, 1, &w)
        if MIDISendEventList(midiOutputPort, obj, &eventList) == noErr {
            return true
        }
        var packetList = MIDIPacketList()
        let p = MIDIPacketListInit(&packetList)
        let bytes: [UInt8] = msgLen == 2 ? [status, data1 & 0x7F] : [status, data1 & 0x7F, data2 & 0x7F]
        _ = MIDIPacketListAdd(&packetList, MemoryLayout<MIDIPacketList>.size, p, 0, bytes.count, bytes)
        return MIDISend(midiOutputPort, obj, &packetList) == noErr
    }

    private func isMidiSourceAllowed(_ sourceUID: Int32) -> Bool {
        let uidStr = "\(sourceUID)"
        stateLock.lock()
        let allowed = enabledMidiInputIDs
        let filter = midiInputFilter
        stateLock.unlock()
        if let allowed = allowed {
            return allowed.contains(uidStr)
        }
        return filter == "all" || filter == uidStr
    }

    private func dispatchMidiChannelMessage(st: UInt8, d1: UInt8, d2: UInt8) {
        stateLock.lock()
        let chFilter = midiChannelFilter
        let isDirect = directMidi
        let learnActive = midiLearnActive
        let learnArmed = midiLearnArmed
        stateLock.unlock()

        let ch = Int(st & 0x0F) + 1
        if chFilter != "all" && Int(chFilter) != ch {
            return
        }

        let cmd = st & 0xF0
        let isPC = (cmd == 0xC0)
        // While MIDI Learn is armed waiting for user control movement, forward events cleanly instead of swallowing
        let willHandleNatively = !learnArmed && isDirect && !isPC && !(cmd == 0xB0 && d1 != 64 && d1 != 1)
        if willHandleNatively {
            audioQueue.async {
                self.processDirectMidi(cmd: cmd, d1: d1, d2: d2)
            }
        }

        // Throttle continuous controller visual IPC only during normal playing (never during MIDI Learn)
        let isHighRateCC = !learnActive && willHandleNatively && ((cmd == 0xB0 && d1 != 64) || cmd == 0xE0)
        if isHighRateCC {
            let now = CFAbsoluteTimeGetCurrent()
            if now - lastVisualMidiCC < 0.06 { return }
            lastVisualMidiCC = now
        }

        let msgType: String
        switch cmd {
        case 0xB0: msgType = "cc"
        case 0x90: msgType = d2 > 0 ? "noteOn" : "noteOff"
        case 0x80: msgType = "noteOff"
        case 0xC0: msgType = "pc"
        case 0xE0: msgType = "pb"
        case 0xA0, 0xD0: msgType = "at"
        default: msgType = "midi"
        }

        DispatchQueue.main.async {
            self.emitEvent("midiEvent", [
                "status": Int(st),
                "data1": Int(d1),
                "data2": Int(d2),
                "channel": ch,
                "type": msgType,
                "handledNatively": willHandleNatively
            ])
        }
    }

    private func handleMIDIEventList(_ eventList: UnsafePointer<MIDIEventList>, sourceUID: Int32) {
        stateLock.lock()
        midiPacketsReceived += 1
        let thruOn = midiThru
        let outId = midiOutputId
        stateLock.unlock()

        if !isMidiSourceAllowed(sourceUID) {
            return
        }

        // MIDI Thru forwarding (macOS 11+ UMP)
        if thruOn, midiOutputPort != 0, outId != "none", let targetUid = MIDIUniqueID(outId) {
            var obj: MIDIObjectRef = 0
            var type: MIDIObjectType = .other
            if MIDIObjectFindByUniqueID(targetUid, &obj, &type) == noErr {
                MIDISendEventList(midiOutputPort, obj, eventList)
            }
        }

        for packetPtr in eventList.unsafeSequence() {
            let wc = min(Int(packetPtr.pointee.wordCount), 64)
            var words: [UInt32] = []
            words.reserveCapacity(wc)
            withUnsafeBytes(of: packetPtr.pointee.words) { raw in
                let bound = raw.bindMemory(to: UInt32.self)
                for idx in 0..<wc {
                    words.append(bound[idx])
                }
            }

            var wi = 0
            while wi < words.count {
                let w0 = words[wi]
                let mt = (w0 >> 28) & 0xF
                switch mt {
                case 0x2:
                    // MIDI 1.0 Channel Voice (32-bit, 1 word)
                    let st = UInt8((w0 >> 16) & 0xFF)
                    let d1 = UInt8((w0 >> 8) & 0x7F)
                    let d2 = UInt8(w0 & 0x7F)
                    if st >= 0x80 && st < 0xF0 {
                        dispatchMidiChannelMessage(st: st, d1: d1, d2: d2)
                    }
                    wi += 1

                case 0x4:
                    // MIDI 2.0 Channel Voice (64-bit, 2 words)
                    guard wi + 1 < words.count else { wi = words.count; break }
                    let w1 = words[wi + 1]
                    let st = UInt8((w0 >> 16) & 0xFF)
                    let cmd = st & 0xF0
                    let ch = st & 0x0F
                    let idxOrNote = UInt8((w0 >> 8) & 0x7F)
                    switch cmd {
                    case 0x90:
                        let vel16 = (w1 >> 16) & 0xFFFF
                        if vel16 == 0 {
                            dispatchMidiChannelMessage(st: 0x80 | ch, d1: idxOrNote, d2: 0)
                        } else {
                            let vel7 = UInt8(max(1, min(127, Int((vel16 >> 9) & 0x7F))))
                            dispatchMidiChannelMessage(st: 0x90 | ch, d1: idxOrNote, d2: vel7)
                        }
                    case 0x80:
                        let vel7 = UInt8(min(127, Int((w1 >> 25) & 0x7F)))
                        dispatchMidiChannelMessage(st: 0x80 | ch, d1: idxOrNote, d2: vel7)
                    case 0xB0:
                        let val7 = UInt8(min(127, Int((w1 >> 25) & 0x7F)))
                        dispatchMidiChannelMessage(st: 0xB0 | ch, d1: idxOrNote, d2: val7)
                    case 0xE0:
                        let val14 = Int((w1 >> 18) & 0x3FFF)
                        dispatchMidiChannelMessage(st: 0xE0 | ch, d1: UInt8(val14 & 0x7F), d2: UInt8((val14 >> 7) & 0x7F))
                    case 0xC0:
                        let prog = UInt8((w1 >> 24) & 0x7F)
                        dispatchMidiChannelMessage(st: 0xC0 | ch, d1: prog, d2: 0)
                    case 0xA0:
                        let pres7 = UInt8(min(127, Int((w1 >> 25) & 0x7F)))
                        dispatchMidiChannelMessage(st: 0xA0 | ch, d1: idxOrNote, d2: pres7)
                    case 0xD0:
                        let pres7 = UInt8(min(127, Int((w1 >> 25) & 0x7F)))
                        dispatchMidiChannelMessage(st: 0xD0 | ch, d1: pres7, d2: 0)
                    default:
                        break
                    }
                    wi += 2

                case 0x0, 0x1, 0x6, 0x7:
                    wi += 1
                case 0x3, 0x8, 0x9, 0xA:
                    wi += 2
                case 0xB, 0xC:
                    wi += 3
                default: // 0x5, 0xD, 0xE, 0xF (128-bit UMP)
                    wi += 4
                }
            }
        }
    }

    private func handleMIDIPacketList(_ packetList: UnsafePointer<MIDIPacketList>, sourceUID: Int32) {
        stateLock.lock()
        midiPacketsReceived += 1
        stateLock.unlock()

        if !isMidiSourceAllowed(sourceUID) {
            return
        }

        // MIDI Thru forwarding
        if midiThru, midiOutputPort != 0, midiOutputId != "none", let targetUid = MIDIUniqueID(midiOutputId) {
            var obj: MIDIObjectRef = 0
            var type: MIDIObjectType = .other
            if MIDIObjectFindByUniqueID(targetUid, &obj, &type) == noErr {
                MIDISend(midiOutputPort, obj, packetList)
            }
        }

        for packetPtr in packetList.unsafeSequence() {
            let len = min(Int(packetPtr.pointee.length), 256)
            withUnsafeBytes(of: packetPtr.pointee.data) { raw in
                var idx = 0
                var runningStatus: UInt8 = 0
                while idx < len {
                    let b0 = raw[idx]
                    let st: UInt8
                    if b0 >= 0xF8 {
                        idx += 1
                        continue
                    } else if b0 >= 0xF0 {
                        runningStatus = 0
                        if b0 == 0xF0 {
                            while idx < len && raw[idx] != 0xF7 { idx += 1 }
                            idx += 1
                        } else if b0 == 0xF1 || b0 == 0xF3 {
                            idx += 2
                        } else if b0 == 0xF2 {
                            idx += 3
                        } else {
                            idx += 1
                        }
                        continue
                    } else if b0 >= 0x80 {
                        st = b0
                        runningStatus = st
                        idx += 1
                    } else if runningStatus >= 0x80 && runningStatus < 0xF0 {
                        st = runningStatus
                    } else {
                        idx += 1
                        continue
                    }

                    let cmd = st & 0xF0
                    let dataLen = (cmd == 0xC0 || cmd == 0xD0) ? 1 : 2
                    guard idx + dataLen <= len else { break }
                    let d1 = raw[idx]
                    let d2 = dataLen == 2 ? raw[idx + 1] : 0
                    idx += dataLen
                    dispatchMidiChannelMessage(st: st, d1: d1, d2: d2)
                }
            }
        }
    }

    private func processDirectMidi(cmd: UInt8, d1: UInt8, d2: UInt8) {
        if cmd == 0x90 && d2 > 0 {
            triggerKeyOn(key: Int(d1), rawVel: Int(d2))
        } else if cmd == 0x80 || (cmd == 0x90 && d2 == 0) {
            triggerKeyOff(key: Int(d1))
        } else if cmd == 0xB0 && d1 == 64 {
            let down = d2 >= 64
            for sec in ["organ", "piano", "synth", "strings"] {
                if down && sectionOn[sec] != true { continue }
                for L in ["A", "B"] {
                    if !down || (layerRouting[sec]?[L]?.on == true) {
                        setSustain(section: sec, layer: L, down: down)
                    }
                }
            }
        } else if cmd == 0xB0 && d1 == 1 {
            let val = Double(d2) / 127.0
            for sec in ["organ", "piano", "synth", "strings"] where sectionOn[sec] == true {
                setModWheel(section: sec, layer: "A", value: val)
                setModWheel(section: sec, layer: "B", value: val)
            }
        } else if cmd == 0xE0 {
            let raw = (Int(d2) << 7) | Int(d1)
            let x = Double(raw - 8192) / 8192.0
            for sec in ["organ", "piano", "synth", "strings"] where sectionOn[sec] == true {
                setPitchBend(section: sec, layer: "A", raw: raw, semis: x * 2.0)
                setPitchBend(section: sec, layer: "B", raw: raw, semis: x * 2.0)
            }
        }
    }

    private func triggerKeyOn(key: Int, rawVel: Int) {
        triggerKeyOff(key: key)
        let norm = Double(rawVel) / 127.0
        let vel = max(1, min(127, Int((127.0 * pow(norm, velCurve)).rounded())))
        var sent: [(section: String, layer: String, note: Int)] = []

        for sec in ["organ", "piano", "synth", "strings"] {
            guard sectionOn[sec] == true else { continue }
            let secOct = sectionOctave[sec] ?? 0
            for L in ["A", "B"] {
                guard let lr = layerRouting[sec]?[L], lr.on else { continue }
                if lr.zone == "lower" && key >= splitNote { continue }
                if lr.zone == "upper" && key < splitNote { continue }
                let note = key + transpose + (secOct + lr.octave) * 12
                guard note >= 0 && note <= 127 else { continue }
                sent.append((sec, L, note))
                triggerSectionNoteOn(section: sec, layer: L, note: note, vel: vel, isSample: synthIsSample)
            }
        }
        heldKeys[key] = sent
    }

    private func triggerKeyOff(key: Int) {
        guard let sent = heldKeys.removeValue(forKey: key) else { return }
        for item in sent {
            triggerSectionNoteOff(section: item.section, layer: item.layer, note: item.note)
        }
    }

    // MARK: - Sampler & Synthesis Control

    private func samplerNode(section: String, layer: String) -> AVAudioUnitSampler? {
        switch (section, layer) {
        case ("piano", "A"): return pianoSamplerA
        case ("piano", "B"): return pianoSamplerB
        case ("strings", "A"): return stringsSamplerA
        case ("strings", "B"): return stringsSamplerB
        case ("synth", "A"): return synthSamplerA
        default: return nil
        }
    }

    private func triggerSectionNoteOn(section: String, layer: String, note: Int, vel: Int, isSample: Bool) {
        guard sectionOn[section] == true else { return }
        if let lState = layerRouting[section]?[layer], !lState.on { return }
        if !engine.isRunning { _ = ensureAudioEngineRunning() }
        let slotKey = "\(section):\(layer)"
        switch section {
        case "organ":
            if dsp.hasNativeBankSlot(slotKey) {
                dsp.nativeBankNoteOnSlot(slotKey, note: Int32(note), velocity: Int32(vel))
            } else {
                dsp.organNoteOn(layer == "B" ? 1 : 0, note: Int32(note))
            }
        case "synth":
            if layer == "A" && (isSample || synthIsSample) && dsp.hasNativeBankSlot(slotKey) {
                dsp.nativeBankNoteOnSlot(slotKey, note: Int32(note), velocity: Int32(vel))
            } else {
                dsp.synthNoteOn(layer == "B" ? 1 : 0, note: Int32(note), velocity: Int32(vel))
            }
        case "piano", "strings":
            if dsp.hasNativeBankSlot(slotKey) {
                dsp.nativeBankNoteOnSlot(slotKey, note: Int32(note), velocity: Int32(vel))
            }
        default:
            break
        }
    }

    private func triggerSectionNoteOff(section: String, layer: String, note: Int) {
        let slotKey = "\(section):\(layer)"
        switch section {
        case "organ":
            if dsp.hasNativeBankSlot(slotKey) {
                dsp.nativeBankNoteOffSlot(slotKey, note: Int32(note))
            } else {
                dsp.organNoteOff(layer == "B" ? 1 : 0, note: Int32(note))
            }
        case "synth":
            if layer == "A" && dsp.hasNativeBankSlot(slotKey) {
                dsp.nativeBankNoteOffSlot(slotKey, note: Int32(note))
            }
            dsp.synthNoteOff(layer == "B" ? 1 : 0, note: Int32(note))
        case "piano", "strings":
            dsp.nativeBankNoteOffSlot(slotKey, note: Int32(note))
        default:
            break
        }
    }

    private func setSustain(section: String, layer: String, down: Bool) {
        let slotKey = "\(section):\(layer)"
        switch section {
        case "synth":
            if layer == "A" { dsp.nativeBankSustainSlot(slotKey, down: down) }
            dsp.synthSustain(layer == "B" ? 1 : 0, down: down)
        case "piano", "strings":
            dsp.nativeBankSustainSlot(slotKey, down: down)
        case "organ":
            if dsp.hasNativeBankSlot(slotKey) {
                dsp.nativeBankSustainSlot(slotKey, down: down)
            }
        default:
            break
        }
    }

    private func setModWheel(section: String, layer: String, value: Double) {
        let slotKey = "\(section):\(layer)"
        switch section {
        case "synth":
            if layer == "A" { dsp.nativeBankModSlot(slotKey, value: value) }
            dsp.synthMod(layer == "B" ? 1 : 0, value: value)
        case "piano", "strings":
            dsp.nativeBankModSlot(slotKey, value: value)
        case "organ":
            if dsp.hasNativeBankSlot(slotKey) {
                dsp.nativeBankModSlot(slotKey, value: value)
            }
        default:
            break
        }
    }

    private func setPitchBend(section: String, layer: String, raw: Int?, semis: Double?) {
        let bend14: UInt16
        if let raw = raw {
            bend14 = UInt16(max(0, min(16383, raw)))
        } else if let semis = semis {
            bend14 = UInt16(max(0, min(16383, Int((8192.0 + (semis / 2.0) * 8191.0).rounded()))))
        } else {
            bend14 = 8192
        }
        let computedSemis = semis ?? (Double(Int(bend14) - 8192) / 8191.0) * 2.0
        let slotKey = "\(section):\(layer)"
        switch section {
        case "synth":
            if layer == "A" { dsp.nativeBankBendSlot(slotKey, semitones: computedSemis) }
            dsp.synthBend(layer == "B" ? 1 : 0, semitones: computedSemis)
        case "piano", "strings":
            dsp.nativeBankBendSlot(slotKey, semitones: computedSemis)
        case "organ":
            if dsp.hasNativeBankSlot(slotKey) {
                dsp.nativeBankBendSlot(slotKey, semitones: computedSemis)
            }
        default:
            break
        }
    }

    private func allNotesOff(section: String, layer: String?) {
        switch section {
        case "organ":
            dsp.organAllOff()
            let layers = layer != nil ? [layer!] : ["A", "B"]
            for L in layers {
                dsp.nativeBankAllOffSlot("organ:\(L)")
            }
        case "synth":
            dsp.nativeBankAllOffSlot("synth:A")
            if layer == "A" { dsp.synthAllOff(0) }
            else if layer == "B" { dsp.synthAllOff(1) }
            else { dsp.synthAllOff(-1) }
        case "piano", "strings":
            let layers = layer != nil ? [layer!] : ["A", "B"]
            for L in layers {
                dsp.nativeBankAllOffSlot("\(section):\(L)")
            }
        default:
            break
        }
    }

    // MARK: - Foundation SoundFont Loading & Cache

    func getLocalLibrary() -> [String: [[String: Any]]] {
        let fm = FileManager.default
        let exts = Set(["sf2", "sf3", "sfz", "npno", "nsmp", "nsmp3", "nsmp4", "wav", "aif", "aiff", "flac", "ogg", "mp3", "svz"])

        func scan(_ dir: URL) -> [[String: Any]] {
            guard let items = try? fm.contentsOfDirectory(at: dir, includingPropertiesForKeys: [.fileSizeKey, .isRegularFileKey], options: [.skipsHiddenFiles]) else {
                return []
            }
            var out: [[String: Any]] = []
            for url in items {
                guard let rv = try? url.resourceValues(forKeys: [.isRegularFileKey, .fileSizeKey]),
                      rv.isRegularFile == true else { continue }
                let ext = url.pathExtension.lowercased()
                if exts.contains(ext) {
                    out.append([
                        "name": url.lastPathComponent,
                        "size": rv.fileSize ?? 0,
                        "path": url.path
                    ])
                }
            }
            return out.sorted { ($0["name"] as? String ?? "") < ($1["name"] as? String ?? "") }
        }

        let rootFiles = scan(soundsRootURL)
        let piano = scan(soundsRootURL.appendingPathComponent("Piano")) + rootFiles
        let strings = scan(soundsRootURL.appendingPathComponent("Strings"))
        let synth = scan(soundsRootURL.appendingPathComponent("Synth"))
        return ["piano": piano, "strings": strings, "synth": synth]
    }

    func checkCachedSf2(key: String) -> [String: Any] {
        let clean = key.replacingOccurrences(of: "[^a-zA-Z0-9._-]", with: "_", options: .regularExpression)
        let dest = convertedCacheURL.appendingPathComponent("\(clean).sf2")
        if FileManager.default.fileExists(atPath: dest.path),
           let attrs = try? FileManager.default.attributesOfItem(atPath: dest.path),
           let size = (attrs[.size] as? NSNumber)?.intValue, size > 0 {
            return ["exists": true, "path": dest.path, "size": size]
        }
        return ["exists": false]
    }

    func cacheConvertedSf2(name: String, key: String, base64: String) throws -> [String: Any] {
        guard let data = Data(base64Encoded: base64, options: .ignoreUnknownCharacters) else {
            throw NSError(domain: "WorkestraPiano", code: 1, userInfo: [NSLocalizedDescriptionKey: "Base64 inválido ao salvar cache."])
        }
        let clean = key.replacingOccurrences(of: "[^a-zA-Z0-9._-]", with: "_", options: .regularExpression)
        let fileName = clean.isEmpty ? name : "\(clean).sf2"
        let dest = convertedCacheURL.appendingPathComponent(fileName)
        try data.write(to: dest, options: .atomic)
        return ["path": dest.path]
    }

    // MARK: - Native Workstation Sample Pads

    private func resolvePadURL(name: String, path: String?, base64: String?) throws -> URL {
        if let path = path, FileManager.default.fileExists(atPath: path) {
            return URL(fileURLWithPath: path)
        }
        if let base64 = base64, let data = Data(base64Encoded: base64, options: .ignoreUnknownCharacters) {
            let padsDir = convertedCacheURL.appendingPathComponent("Pads", isDirectory: true)
            try? FileManager.default.createDirectory(at: padsDir, withIntermediateDirectories: true)
            let safe = name.replacingOccurrences(of: "[^a-zA-Z0-9._-]", with: "_", options: .regularExpression)
            let dest = padsDir.appendingPathComponent(safe.isEmpty ? "pad.wav" : safe)
            try data.write(to: dest, options: .atomic)
            return dest
        }
        throw NSError(domain: "WorkestraPiano", code: 10, userInfo: [NSLocalizedDescriptionKey: "Amostra de pad não encontrada."])
    }

    private func decodeAudioToEngineBuffer(url: URL) throws -> (buffer: AVAudioPCMBuffer, duration: Double) {
        let file = try AVAudioFile(forReading: url)
        let srcFormat = file.processingFormat
        let srcFrames = AVAudioFrameCount(file.length)
        let duration = srcFormat.sampleRate > 0 ? Double(file.length) / srcFormat.sampleRate : 0.0

        guard let srcBuffer = AVAudioPCMBuffer(pcmFormat: srcFormat, frameCapacity: srcFrames) else {
            throw NSError(domain: "WorkestraPiano", code: 11, userInfo: [NSLocalizedDescriptionKey: "Falha ao alocar buffer de áudio."])
        }
        try file.read(into: srcBuffer)

        if srcFormat.sampleRate == stereoFormat.sampleRate && srcFormat.channelCount == stereoFormat.channelCount {
            return (srcBuffer, duration)
        }

        guard let converter = AVAudioConverter(from: srcFormat, to: stereoFormat) else {
            throw NSError(domain: "WorkestraPiano", code: 12, userInfo: [NSLocalizedDescriptionKey: "Formato de áudio incompatível."])
        }
        let ratio = stereoFormat.sampleRate / max(1.0, srcFormat.sampleRate)
        let outFrames = AVAudioFrameCount(max(1.0, ceil(Double(srcFrames) * ratio)))
        guard let outBuffer = AVAudioPCMBuffer(pcmFormat: stereoFormat, frameCapacity: outFrames) else {
            throw NSError(domain: "WorkestraPiano", code: 13, userInfo: [NSLocalizedDescriptionKey: "Falha ao converter buffer de áudio."])
        }
        var consumed = false
        var convError: NSError?
        _ = converter.convert(to: outBuffer, error: &convError) { _, outStatus in
            if consumed {
                outStatus.pointee = .endOfStream
                return nil
            }
            consumed = true
            outStatus.pointee = .haveData
            return srcBuffer
        }
        if let err = convError { throw err }
        return (outBuffer, duration)
    }

    func loadPadSample(index: Int, name: String, path: String?, base64: String?) throws -> [String: Any] {
        guard index >= 0 && index < padPlayers.count else {
            throw NSError(domain: "WorkestraPiano", code: 14, userInfo: [NSLocalizedDescriptionKey: "Pad inválido"])
        }
        let url = try resolvePadURL(name: name, path: path, base64: base64)
        let (buf, duration) = try decodeAudioToEngineBuffer(url: url)
        padBuffers[index] = buf
        return [
            "path": url.path,
            "duration": duration,
            "kind": duration > 3.0 ? "loop" : "pad"
        ]
    }

    func playPadSample(index: Int, loop: Bool) {
        guard index >= 0 && index < padPlayers.count, let buf = padBuffers[index] else { return }
        let player = padPlayers[index]
        let gen = (padGeneration[index] ?? 0) + 1
        padGeneration[index] = gen
        player.stop()
        if !engine.isRunning { _ = ensureAudioEngineRunning() }
        let opts: AVAudioPlayerNodeBufferOptions = loop ? .loops : []
        player.scheduleBuffer(buf, at: nil, options: opts) { [weak self] in
            guard let self = self else { return }
            self.audioQueue.async {
                if self.padGeneration[index] == gen && !loop {
                    DispatchQueue.main.async {
                        self.emitEvent("padEnded", ["index": index])
                    }
                }
            }
        }
        player.play()
    }

    func stopPadSample(index: Int) {
        guard index >= 0 && index < padPlayers.count else { return }
        padGeneration[index] = (padGeneration[index] ?? 0) + 1
        padPlayers[index].stop()
    }

    func stopAllPads() {
        for i in 0..<padPlayers.count {
            padGeneration[i] = (padGeneration[i] ?? 0) + 1
            padPlayers[i].stop()
        }
        padPreviewPlayer.stop()
        updateContinuousPad(playing: false, key: contPadKey, octave: contPadOctave)
        padTimbreSampler.sendMIDIEvent(0xB0, data1: 123, data2: 0)
        padTimbreSampler.sendMIDIEvent(0xB0, data1: 120, data2: 0)
    }

    private func stopCustomPadTimbreSound() {
        if let n = activePadSamplerNote {
            padTimbreSampler.stopNote(n, onChannel: 0)
            activePadSamplerNote = nil
        }
        padTimbreSampler.sendMIDIEvent(0xB0, data1: 123, data2: 0)
    }

    func loadPadTimbre(kind: String, name: String, path: String?, base64: String?) throws -> [String: Any] {
        stopCustomPadTimbreSound()
        dsp.setContinuousPadPlaying(false, key: 0, octave: 0)

        if kind == "native" {
            dsp.clearContinuousPadAudioSamples()
            padTimbreKind = .nativeDSP
            if contPadPlaying {
                updateContinuousPad(playing: true, key: contPadKey, octave: contPadOctave)
            }
            return ["kind": "native", "name": "Pad Nativo"]
        }

        if kind == "sf2" {
            dsp.clearContinuousPadAudioSamples()
            let resolvedURL: URL
            if let path = path, FileManager.default.fileExists(atPath: path) {
                resolvedURL = URL(fileURLWithPath: path)
            } else if let base64 = base64, let data = Data(base64Encoded: base64, options: .ignoreUnknownCharacters) {
                let padsDir = convertedCacheURL.appendingPathComponent("Pads", isDirectory: true)
                try? FileManager.default.createDirectory(at: padsDir, withIntermediateDirectories: true)
                let safe = name.replacingOccurrences(of: "[^a-zA-Z0-9._-]", with: "_", options: .regularExpression)
                let dest = padsDir.appendingPathComponent(safe.hasSuffix(".sf2") ? safe : "\(safe).sf2")
                try data.write(to: dest, options: .atomic)
                resolvedURL = dest
            } else {
                throw NSError(domain: "WorkestraPiano", code: 20, userInfo: [NSLocalizedDescriptionKey: "Arquivo SoundFont do pad não encontrado."])
            }
            do {
                try padTimbreSampler.loadSoundBankInstrument(at: resolvedURL, program: 0, bankMSB: UInt8(kAUSampler_DefaultMelodicBankMSB), bankLSB: 0)
            } catch {
                try padTimbreSampler.loadSoundBankInstrument(at: resolvedURL, program: 0, bankMSB: UInt8(kAUSampler_DefaultPercussionBankMSB), bankLSB: 0)
            }
            padTimbreKind = .samplerSF2
            if contPadPlaying {
                updateContinuousPad(playing: true, key: contPadKey, octave: contPadOctave)
            }
            return ["kind": "sf2", "name": name, "path": resolvedURL.path]
        }

        let url = try resolvePadURL(name: name, path: path, base64: base64)
        let (buf, _) = try decodeAudioToEngineBuffer(url: url)
        guard let chData = buf.floatChannelData, buf.frameLength > 0 else {
            throw NSError(domain: "WorkestraPiano", code: 21, userInfo: [NSLocalizedDescriptionKey: "Buffer de áudio do pad vazio."])
        }
        let ch0 = chData[0]
        let ch1 = buf.format.channelCount >= 2 ? chData[1] : chData[0]
        dsp.setContinuousPadAudioSamplesLeft(ch0, right: ch1, frameCount: Int32(buf.frameLength), sampleRate: buf.format.sampleRate)
        padTimbreKind = .audioLoop
        if contPadPlaying {
            updateContinuousPad(playing: true, key: contPadKey, octave: contPadOctave)
        }
        return ["kind": "audio", "name": name, "path": url.path]
    }

    func updateContinuousPad(playing: Bool, key: Int, octave: Int) {
        let prevPlaying = contPadPlaying
        contPadPlaying = playing
        contPadKey = max(0, min(11, key))
        contPadOctave = (octave != 0) ? 1 : 0

        if contPadPlaying && !engine.isRunning {
            _ = ensureAudioEngineRunning()
        }

        switch padTimbreKind {
        case .nativeDSP, .audioLoop:
            stopCustomPadTimbreSound()
            dsp.setContinuousPadPlaying(contPadPlaying, key: Int32(contPadKey), octave: Int32(contPadOctave))
        case .samplerSF2:
            dsp.setContinuousPadPlaying(false, key: 0, octave: 0)
            let targetNote = UInt8(max(0, min(127, 48 + contPadKey + contPadOctave * 12)))
            if !contPadPlaying {
                if let n = activePadSamplerNote {
                    padTimbreSampler.stopNote(n, onChannel: 0)
                    activePadSamplerNote = nil
                }
            } else if !prevPlaying || activePadSamplerNote != targetNote {
                if let old = activePadSamplerNote {
                    padTimbreSampler.stopNote(old, onChannel: 0)
                }
                padTimbreSampler.startNote(targetNote, withVelocity: 100, onChannel: 0)
                activePadSamplerNote = targetNote
            }
        }
    }

    func previewPadSample(name: String, path: String?, base64: String?) throws {
        let url = try resolvePadURL(name: name, path: path, base64: base64)
        let (buf, _) = try decodeAudioToEngineBuffer(url: url)
        padPreviewPlayer.stop()
        if !engine.isRunning { _ = ensureAudioEngineRunning() }
        padPreviewPlayer.scheduleBuffer(buf, at: nil, options: [], completionHandler: nil)
        padPreviewPlayer.play()
    }

    func readFileSlice(path: String, start: Int, end: Int) throws -> [String: Any] {
        let url = URL(fileURLWithPath: path)
        let fh = try FileHandle(forReadingFrom: url)
        defer { try? fh.close() }
        if start > 0 {
            try fh.seek(toOffset: UInt64(start))
        }
        let data: Data
        if end > start {
            data = try fh.read(upToCount: end - start) ?? Data()
        } else {
            data = try fh.readToEnd() ?? Data()
        }
        return ["base64": data.base64EncodedString()]
    }

    private func loadSoundFont(section: String, layer: String, name: String, path: String?, base64: String?, bank: Int, preset: Int) throws -> [String: Any] {
        let resolvedURL: URL
        if let path = path, FileManager.default.fileExists(atPath: path) {
            resolvedURL = URL(fileURLWithPath: path)
        } else if let base64 = base64, let data = Data(base64Encoded: base64, options: .ignoreUnknownCharacters) {
            let safeName = name.replacingOccurrences(of: "[^a-zA-Z0-9._-]", with: "_", options: .regularExpression)
            let dest = convertedCacheURL.appendingPathComponent(safeName)
            try data.write(to: dest, options: .atomic)
            resolvedURL = dest
        } else {
            return [
                "status": "failed",
                "error": "Arquivo não encontrado: \(name)"
            ]
        }

        audioQueue.sync {
            if !engine.isRunning { _ = ensureAudioEngineRunning() }
        }

        let key = "\(section):\(layer)"
        let nativeResult = dsp.loadNativeBankSync(fromPath: resolvedURL.path, slot: key, bank: Int32(bank), preset: Int32(preset))
        dsp.reclaimRetiredNativeBanks()
        let status = nativeResult["status"] as? String ?? "failed"
        if status != "loaded" {
            let reason = nativeResult["error"] as? String ?? "Formato não suportado ou arquivo inválido."
            return [
                "status": "failed",
                "path": resolvedURL.path,
                "error": reason
            ]
        }

        audioQueue.sync {
            var st = samplerStates[key] ?? LoadedSamplerState()
            st.url = resolvedURL
            st.bank = (nativeResult["bank"] as? NSNumber)?.intValue ?? bank
            st.preset = (nativeResult["preset"] as? NSNumber)?.intValue ?? preset
            st.active = true
            samplerStates[key] = st
            updateSectionGains()
        }

        return nativeResult
    }

    private func updateSectionGains() {
        let layerGain: (String, String) -> Float = { sec, L in
            let lvl = self.layerRouting[sec]?[L]?.level ?? 0.8
            return pow(lvl / 0.8, 2)
        }

        let outFmt = engine.outputNode.outputFormat(forBus: 0)
        let hwCh = max(1, Int(outFmt.channelCount))
        let stereoMode = !discreteGraphActive
        let mask = computeOutputChannelMask(hwChannels: hwCh)

        let applyStereoRoute: (AVAudioMixerNode, String) -> Float = { mixer, routeKey in
            let r = self.parseRoute(self.instrumentRouting[routeKey] ?? "main", hwChannels: hwCh)
            if r.muted { return 0.0 }
            if !stereoMode {
                mixer.pan = 0.0
                return 1.0
            }
            if r.mono {
                if r.chL == 0 {
                    if (mask & 0x1) == 0 { return 0.0 }
                    mixer.pan = -1.0
                    return 1.0
                }
                if r.chL == 1 {
                    if (mask & 0x2) == 0 { return 0.0 }
                    mixer.pan = 1.0
                    return 1.0
                }
            }
            mixer.pan = 0.0
            return (mask & 0x3) == 0 ? 0.0 : 1.0
        }

        let pGainA = (sectionOn["piano"] == true && layerRouting["piano"]?["A"]?.on == true && samplerStates["piano:A"]?.active == true)
            ? layerGain("piano", "A") * (sectionLevels["piano"] ?? 0.85) * applyStereoRoute(pianoGainA, "pianoA") : 0.0
        let pGainB = (sectionOn["piano"] == true && layerRouting["piano"]?["B"]?.on == true && samplerStates["piano:B"]?.active == true)
            ? layerGain("piano", "B") * (sectionLevels["piano"] ?? 0.85) * applyStereoRoute(pianoGainB, "pianoB") : 0.0
        pianoGainA.outputVolume = pGainA
        pianoGainB.outputVolume = pGainB

        let sGainA = (sectionOn["strings"] == true && layerRouting["strings"]?["A"]?.on == true && samplerStates["strings:A"]?.active == true)
            ? layerGain("strings", "A") * (sectionLevels["strings"] ?? 0.85) * 0.7 : 0.0
        let sGainB = (sectionOn["strings"] == true && layerRouting["strings"]?["B"]?.on == true && samplerStates["strings:B"]?.active == true)
            ? layerGain("strings", "B") * (sectionLevels["strings"] ?? 0.85) * 0.7 : 0.0
        stringsGainA.outputVolume = sGainA
        stringsGainB.outputVolume = sGainB
        stringsSectionMixer.outputVolume = applyStereoRoute(stringsSectionMixer, "synthC")

        let synSampleVol = (sectionOn["synth"] == true && layerRouting["synth"]?["A"]?.on == true && synthIsSample)
            ? layerGain("synth", "A") * (sectionLevels["synth"] ?? 0.85) * 0.7 * applyStereoRoute(synthSampleGain, "synthA") : 0.0
        synthSampleGain.outputVolume = synSampleVol

        let organVol = (sectionOn["organ"] == true) ? (sectionLevels["organ"] ?? 0.85) : 0.0
        dsp.setSectionLevel("organ", value: Float(organVol))
        let synthVol = (sectionOn["synth"] == true) ? (sectionLevels["synth"] ?? 0.85) : 0.0
        dsp.setSectionLevel("synth", value: Float(synthVol))
        let pianoVol = (sectionOn["piano"] == true) ? (sectionLevels["piano"] ?? 0.85) : 0.0
        dsp.setSectionLevel("piano", value: Float(pianoVol))
        let stringsVol = (sectionOn["strings"] == true) ? (sectionLevels["strings"] ?? 0.85) : 0.0
        dsp.setSectionLevel("strings", value: Float(stringsVol))
    }

    // MARK: - Unified JS Message Router

    func handleRequest(type: String, payload: [String: Any]) throws -> [String: Any] {
        switch type {
        case "getAudioMidiState":
            return getAudioMidiState()
        case "rescanMidi":
            return rescanMidi()
        case "setAudioDriver":
            return setAudioDriver(payload["driver"] as? String ?? "coreaudio")
        case "setAudioDevice":
            return setAudioDevice(uid: payload["deviceId"] as? String ?? "default")
        case "setAudioInputDevice":
            return setAudioInputDevice(uid: payload["deviceId"] as? String ?? "default")
        case "setAudioChannels":
            let outCh = payload["outputChannels"] as? [Int]
            let inCh = payload["inputChannels"] as? [Int]
            return setAudioChannels(outputIndices: outCh, inputIndices: inCh)
        case "setAudioRouting":
            let map = payload["routing"] as? [String: String] ?? [:]
            return setAudioRouting(map)
        case "setSampleRate":
            let sr = (payload["sampleRate"] as? NSNumber)?.doubleValue ?? 44100.0
            return setSampleRate(sr)
        case "setBufferSamples":
            return setBufferSamples((payload["samples"] as? NSNumber)?.intValue ?? 256)
        case "restartAudioEngine":
            return restartAudioEngine()
        case "resetAudioDevice":
            return resetAudioDevice()
        case "testMidiOut":
            let outId = payload["outputId"] as? String
            let noteOnSent = sendMidiOut(status: 0x90, data1: 60, data2: 96, targetOutputId: outId)
            midiQueue.asyncAfter(deadline: .now() + 0.25) { [weak self] in
                self?.sendMidiOut(status: 0x80, data1: 60, data2: 0, targetOutputId: outId)
            }
            return ["sent": noteOnSent]
        case "sendMidiOut":
            let st = UInt8(max(0, min(255, (payload["status"] as? NSNumber)?.intValue ?? 0xB0)))
            let d1 = UInt8(max(0, min(127, (payload["data1"] as? NSNumber)?.intValue ?? 0)))
            let d2 = UInt8(max(0, min(127, (payload["data2"] as? NSNumber)?.intValue ?? 0)))
            let outId = payload["outputId"] as? String
            let sent = sendMidiOut(status: st, data1: d1, data2: d2, targetOutputId: outId)
            return ["sent": sent]
        case "getLocalLibrary":
            return getLocalLibrary()
        case "checkCachedSf2":
            return checkCachedSf2(key: payload["key"] as? String ?? "")
        case "cacheConvertedSf2":
            return try cacheConvertedSf2(
                name: payload["name"] as? String ?? "sound.sf2",
                key: payload["key"] as? String ?? "converted",
                base64: payload["base64"] as? String ?? ""
            )
        case "loadPadSample":
            return try audioQueue.sync {
                return try loadPadSample(
                    index: (payload["index"] as? NSNumber)?.intValue ?? 0,
                    name: payload["name"] as? String ?? "pad.wav",
                    path: payload["path"] as? String,
                    base64: payload["base64"] as? String
                )
            }
        case "loadPadTimbre":
            return try audioQueue.sync {
                return try loadPadTimbre(
                    kind: payload["kind"] as? String ?? "native",
                    name: payload["name"] as? String ?? "Pad Nativo",
                    path: payload["path"] as? String,
                    base64: payload["base64"] as? String
                )
            }
        case "previewPad":
            try audioQueue.sync {
                try previewPadSample(
                    name: payload["name"] as? String ?? "pad.wav",
                    path: payload["path"] as? String,
                    base64: payload["base64"] as? String
                )
            }
            return [:]
        case "readFileSlice":
            return try readFileSlice(
                path: payload["path"] as? String ?? "",
                start: (payload["start"] as? NSNumber)?.intValue ?? 0,
                end: (payload["end"] as? NSNumber)?.intValue ?? -1
            )
        case "loadSound":
            return try loadSoundFont(
                section: payload["section"] as? String ?? "piano",
                layer: payload["layer"] as? String ?? "A",
                name: payload["name"] as? String ?? "sound.sf2",
                path: payload["path"] as? String,
                base64: payload["base64"] as? String,
                bank: (payload["bank"] as? NSNumber)?.intValue ?? 0,
                preset: (payload["preset"] as? NSNumber)?.intValue ?? 0
            )
        default:
            handleFireAndForget(type: type, payload: payload)
            return [:]
        }
    }

    func handleFireAndForget(type: String, payload: [String: Any]) {
        audioQueue.async {
            switch type {
            case "setMidiConfig":
                self.stateLock.lock()
                self.midiInputFilter = payload["inputId"] as? String ?? "all"
                if let ids = payload["enabledInputIds"] as? [String] {
                    self.enabledMidiInputIDs = Set(ids)
                } else {
                    self.enabledMidiInputIDs = nil
                }
                self.midiChannelFilter = payload["channel"] as? String ?? "all"
                self.midiOutputId = payload["outputId"] as? String ?? "none"
                self.midiThru = payload["thru"] as? Bool ?? false
                if let learnAct = payload["learnActive"] as? Bool {
                    self.midiLearnActive = learnAct
                }
                if let learnArm = payload["learnArmed"] as? Bool {
                    self.midiLearnArmed = learnArm
                }
                self.stateLock.unlock()

            case "sendMidiOut":
                let st = UInt8(max(0, min(255, (payload["status"] as? NSNumber)?.intValue ?? 0xB0)))
                let d1 = UInt8(max(0, min(127, (payload["data1"] as? NSNumber)?.intValue ?? 0)))
                let d2 = UInt8(max(0, min(127, (payload["data2"] as? NSNumber)?.intValue ?? 0)))
                let outId = payload["outputId"] as? String
                self.sendMidiOut(status: st, data1: d1, data2: d2, targetOutputId: outId)

            case "testChime":
                _ = self.ensureAudioEngineRunning()
                self.dsp.triggerTestChime()

            case "playPad":
                self.playPadSample(index: (payload["index"] as? NSNumber)?.intValue ?? 0, loop: payload["loop"] as? Bool ?? false)

            case "stopPad":
                self.stopPadSample(index: (payload["index"] as? NSNumber)?.intValue ?? 0)

            case "stopAllPads":
                self.stopAllPads()

            case "continuousPad":
                let playing = payload["playing"] as? Bool ?? false
                let key = (payload["key"] as? NSNumber)?.intValue ?? 0
                let octave = (payload["octave"] as? NSNumber)?.intValue ?? 0
                self.updateContinuousPad(playing: playing, key: key, octave: octave)

            case "padTimbreNote":
                let note = UInt8(max(0, min(127, (payload["note"] as? NSNumber)?.intValue ?? 60)))
                let on = payload["on"] as? Bool ?? false
                if self.padTimbreKind == .samplerSF2 {
                    if on {
                        if !self.engine.isRunning { _ = self.ensureAudioEngineRunning() }
                        let vel = UInt8(max(1, min(127, (payload["vel"] as? NSNumber)?.intValue ?? 100)))
                        self.padTimbreSampler.startNote(note, withVelocity: vel, onChannel: 0)
                    } else {
                        self.padTimbreSampler.stopNote(note, onChannel: 0)
                    }
                }

            case "stopPadPreview":
                self.padPreviewPlayer.stop()

            case "unloadSound":
                let sec = payload["section"] as? String ?? "piano"
                let layer = payload["layer"] as? String ?? "A"
                self.allNotesOff(section: sec, layer: layer)
                self.dsp.unloadNativeBankSlot("\(sec):\(layer)")
                self.dsp.reclaimRetiredNativeBanks()
                var st = self.samplerStates["\(sec):\(layer)"] ?? LoadedSamplerState()
                st.url = nil
                self.samplerStates["\(sec):\(layer)"] = st

            case "selectPreset":
                let sec = payload["section"] as? String ?? "synth"
                let layer = payload["layer"] as? String ?? "A"
                let bank = (payload["bank"] as? NSNumber)?.intValue ?? 0
                let preset = (payload["preset"] as? NSNumber)?.intValue ?? 0
                self.dsp.selectNativeBankPreset(forSlot: "\(sec):\(layer)", bank: Int32(bank), preset: Int32(preset))

            case "sectionActive":
                let sec = payload["section"] as? String ?? "piano"
                let layer = payload["layer"] as? String ?? "A"
                let on = payload["on"] as? Bool ?? true
                var st = self.samplerStates["\(sec):\(layer)"] ?? LoadedSamplerState()
                st.active = on
                self.samplerStates["\(sec):\(layer)"] = st
                if !on { self.allNotesOff(section: sec, layer: layer) }
                self.updateSectionGains()

            case "sectionOn":
                let sec = payload["section"] as? String ?? "piano"
                let on = payload["on"] as? Bool ?? false
                self.sectionOn[sec] = on
                if !on { self.allNotesOff(section: sec, layer: nil) }
                self.updateSectionGains()

            case "sectionOctave":
                let sec = payload["section"] as? String ?? "piano"
                self.sectionOctave[sec] = (payload["octave"] as? NSNumber)?.intValue ?? 0

            case "transpose":
                self.transpose = (payload["value"] as? NSNumber)?.intValue ?? 0

            case "split":
                self.splitNote = (payload["note"] as? NSNumber)?.intValue ?? 60

            case "routing":
                if let curve = (payload["curve"] as? NSNumber)?.doubleValue { self.velCurve = curve }
                if let direct = payload["directMidi"] as? Bool {
                    self.stateLock.lock()
                    self.directMidi = direct
                    self.stateLock.unlock()
                }

            case "layer":
                let sec = payload["section"] as? String ?? "piano"
                let layer = payload["layer"] as? String ?? "A"
                if let patch = payload["patch"] as? [String: Any] {
                    var lr = self.layerRouting[sec]?[layer] ?? LayerRouting(on: true)
                    if let on = patch["on"] as? Bool { lr.on = on }
                    if let lvl = (patch["level"] as? NSNumber)?.doubleValue {
                        lr.level = Float(max(0.0, min(1.0, lvl)))
                        self.dsp.setLayerLevel(sec, layer: layer, value: lr.level)
                    }
                    if let oct = (patch["octave"] as? NSNumber)?.intValue { lr.octave = oct }
                    if let zone = patch["zone"] as? String { lr.zone = zone }
                    self.layerRouting[sec]?[layer] = lr
                    self.updateSectionGains()
                }

            case "noteOn":
                let sec = payload["section"] as? String ?? "piano"
                let layer = payload["layer"] as? String ?? "A"
                let note = (payload["note"] as? NSNumber)?.intValue ?? 60
                let vel = (payload["vel"] as? NSNumber)?.intValue ?? 100
                let isSample = payload["sample"] as? Bool ?? false
                self.triggerSectionNoteOn(section: sec, layer: layer, note: note, vel: vel, isSample: isSample)

            case "noteOff":
                let sec = payload["section"] as? String ?? "piano"
                let layer = payload["layer"] as? String ?? "A"
                let note = (payload["note"] as? NSNumber)?.intValue ?? 60
                self.triggerSectionNoteOff(section: sec, layer: layer, note: note)

            case "sustain":
                let sec = payload["section"] as? String ?? "piano"
                let layer = payload["layer"] as? String ?? "A"
                let down = payload["down"] as? Bool ?? false
                self.setSustain(section: sec, layer: layer, down: down)

            case "pitchBend":
                let sec = payload["section"] as? String ?? "piano"
                let layer = payload["layer"] as? String ?? "A"
                self.setPitchBend(section: sec, layer: layer, raw: (payload["raw"] as? NSNumber)?.intValue, semis: (payload["semis"] as? NSNumber)?.doubleValue)

            case "modWheel":
                let sec = payload["section"] as? String ?? "piano"
                let layer = payload["layer"] as? String ?? "A"
                self.setModWheel(section: sec, layer: layer, value: (payload["value"] as? NSNumber)?.doubleValue ?? 0.0)

            case "allOff":
                self.allNotesOff(section: payload["section"] as? String ?? "piano", layer: payload["layer"] as? String)
                self.dsp.reclaimRetiredNativeBanks()

            case "synthParam":
                let layerStr = payload["layer"] as? String ?? "A"
                let param = payload["param"] as? String ?? ""
                let numVal = (payload["value"] as? NSNumber)?.doubleValue ?? 0.0
                let strVal = payload["value"] as? String
                if layerStr == "A" && param == "osc", let sv = strVal {
                    self.synthIsSample = (sv == "sample")
                    self.updateSectionGains()
                }
                self.dsp.setSynthLayer(layerStr == "B" ? 1 : 0, param: param, numberValue: numVal, stringValue: strVal)

            case "organ":
                let action = payload["action"] as? String ?? ""
                switch action {
                case "bar":
                    self.dsp.setOrganBar(
                        Int32((payload["manual"] as? NSNumber)?.intValue ?? 0),
                        index: Int32((payload["index"] as? NSNumber)?.intValue ?? 0),
                        level: Int32((payload["level"] as? NSNumber)?.intValue ?? 0)
                    )
                case "model":
                    self.dsp.setOrganModel(Int32((payload["manual"] as? NSNumber)?.intValue ?? 0), model: payload["model"] as? String ?? "b3")
                case "perc":
                    if let p = payload["perc"] as? [String: Any] {
                        self.dsp.setOrganPercOn(p["on"] as? Bool ?? false, third: p["third"] as? Bool ?? false, fast: p["fast"] as? Bool ?? false)
                    }
                case "vib":
                    self.dsp.setOrganVibMode(Int32((payload["mode"] as? NSNumber)?.intValue ?? 0))
                case "drive":
                    self.dsp.setOrganDrive((payload["value"] as? NSNumber)?.doubleValue ?? 0.0)
                case "rotary":
                    self.dsp.setOrganRotaryMode(Int32(payload["mode"] as? Int ?? 0))
                default:
                    break
                }

            case "fx":
                self.applyFX(payload: payload)

            default:
                break
            }
        }
    }

    private func applyFX(payload: [String: Any]) {
        let param = payload["param"] as? String ?? ""
        let val = (payload["value"] as? NSNumber)?.doubleValue ?? 0.0
        switch param {
        case "master":
            masterVolume = Float(val * val * 1.2)
            engine.mainMixerNode.outputVolume = masterVolume
        case "bass":
            masterEQ.bands[0].gain = Float((val - 0.5) * 30.0)
            masterEQ.bypass = abs(masterEQ.bands[0].gain) < 0.05 && abs(masterEQ.bands[1].gain) < 0.05 && abs(masterEQ.bands[2].gain) < 0.05
        case "mid":
            masterEQ.bands[1].gain = Float((val - 0.5) * 24.0)
            masterEQ.bypass = abs(masterEQ.bands[0].gain) < 0.05 && abs(masterEQ.bands[1].gain) < 0.05 && abs(masterEQ.bands[2].gain) < 0.05
        case "treble":
            masterEQ.bands[2].gain = Float((val - 0.5) * 30.0)
            masterEQ.bypass = abs(masterEQ.bands[0].gain) < 0.05 && abs(masterEQ.bands[1].gain) < 0.05 && abs(masterEQ.bands[2].gain) < 0.05
        case "delay":
            let wet = Float(max(0.0, min(100.0, val * 70.0)))
            delayUnit.wetDryMix = wet
            delayUnit.bypass = wet <= 0.01
        case "delayTime":
            delayUnit.delayTime = 0.08 + val * 0.92
        case "delayFeedback":
            delayUnit.feedback = Float(max(-100.0, min(95.0, val * 88.0)))
        case "delayMode":
            let m = payload["value"] as? String ?? "pingpong"
            delayUnit.lowPassCutoff = (m == "tape") ? 2500 : 3800
        case "reverb":
            let wet = Float(max(0.0, min(100.0, val * 65.0)))
            reverbUnit.wetDryMix = wet
            reverbUnit.bypass = wet <= 0.01
        case "reverbType":
            let t = payload["value"] as? String ?? "stage"
            switch t {
            case "room": reverbUnit.loadFactoryPreset(.smallRoom)
            case "hall": reverbUnit.loadFactoryPreset(.largeHall)
            case "plate": reverbUnit.loadFactoryPreset(.plate)
            case "spring": reverbUnit.loadFactoryPreset(.mediumRoom)
            default: reverbUnit.loadFactoryPreset(.mediumHall)
            }
        case "reverbTone":
            // AVAudioUnitReverb exposes wetDryMix; tone shaping via master highShelf tint if desired
            break
        case "stringsCutoff":
            let layer = payload["layer"] as? String ?? "A"
            let hz = Float(min(20000.0, 80.0 * pow(2.0, val * 8.0)))
            if layer == "B" {
                stringsFilterB.bands[0].frequency = hz
                stringsFilterB.bypass = hz >= 19500.0
            } else {
                stringsFilterA.bands[0].frequency = hz
                stringsFilterA.bypass = hz >= 19500.0
            }
        case "timbre":
            let mode = Int(val)
            let band = pianoTimbreEQ.bands[0]
            switch mode {
            case 1:
                band.filterType = .highShelf
                band.frequency = 2500
                band.gain = -9
                band.bypass = false
                pianoTimbreEQ.bypass = false
            case 2:
                band.filterType = .parametric
                band.frequency = 1600
                band.bandwidth = 1.1
                band.gain = 5
                band.bypass = false
                pianoTimbreEQ.bypass = false
            case 3:
                band.filterType = .highShelf
                band.frequency = 3800
                band.gain = 7
                band.bypass = false
                pianoTimbreEQ.bypass = false
            default:
                band.bypass = true
                pianoTimbreEQ.bypass = true
            }
        case "sectionLevel":
            let sec = payload["section"] as? String ?? "piano"
            let g = Float(val * val * 1.4)
            sectionLevels[sec] = g
            dsp.setSectionLevel(sec, value: Float(val))
            updateSectionGains()
        case "perfMode":
            let studio = (payload["value"] as? String) == "studio"
            dsp.setPerfModeStudio(studio)
        default:
            break
        }
    }
}
