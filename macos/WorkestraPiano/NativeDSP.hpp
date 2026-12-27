#import <Foundation/Foundation.h>
#import <CoreAudio/CoreAudioTypes.h>
#import <AudioToolbox/AudioToolbox.h>

NS_ASSUME_NONNULL_BEGIN

@interface WorkestraChannelRouterAU : AUAudioUnit
@property (nonatomic, assign) int targetLeftChannel;
@property (nonatomic, assign) int targetRightChannel;
@property (nonatomic, assign) BOOL monoSum;
@property (nonatomic, assign) BOOL muted;
@property (nonatomic, assign) uint32_t outputChannelMask;
+ (void)registerIfNeeded;
+ (AudioComponentDescription)componentDescription;
@end

@interface WorkestraNativeDSP : NSObject

- (instancetype)initWithSampleRate:(double)sampleRate;
- (void)setSampleRate:(double)sampleRate;
- (void)setPerfModeStudio:(BOOL)studio;
- (void)setSectionLevel:(NSString *)section value:(float)value;
- (void)setLayerLevel:(NSString *)section layer:(NSString *)layer value:(float)value;

// Synth A & B (layer 0 = A, layer 1 = B)
- (void)setSynthLayer:(int)layer param:(NSString *)param numberValue:(double)value stringValue:(nullable NSString *)strValue;
- (void)synthNoteOn:(int)layer note:(int)note velocity:(int)vel NS_SWIFT_NAME(synthNoteOn(_:note:velocity:));
- (void)synthNoteOff:(int)layer note:(int)note NS_SWIFT_NAME(synthNoteOff(_:note:));
- (void)synthSustain:(int)layer down:(BOOL)down;
- (void)synthBend:(int)layer semitones:(double)semis;
- (void)synthMod:(int)layer value:(double)value;
- (void)synthAllOff:(int)layer NS_SWIFT_NAME(synthAllOff(_:));

// Organ (manual 0 = A, 1 = B)
- (void)setOrganBar:(int)manual index:(int)index level:(int)level;
- (void)setOrganModel:(int)manual model:(NSString *)model;
- (void)setOrganPercOn:(BOOL)on third:(BOOL)third fast:(BOOL)fast NS_SWIFT_NAME(setOrganPercOn(_:third:fast:));
- (void)setOrganVibMode:(int)mode;
- (void)setOrganDrive:(double)value;
- (void)setOrganRotaryMode:(int)mode;
- (void)organNoteOn:(int)manual note:(int)note NS_SWIFT_NAME(organNoteOn(_:note:));
- (void)organNoteOff:(int)manual note:(int)note NS_SWIFT_NAME(organNoteOff(_:note:));
- (void)organAllOff;

// Test chime
- (void)triggerTestChime;

// Continuous Ambient Drone Pad (key: 0=C .. 11=B, octave: 0 ou 1)
- (void)setContinuousPadPlaying:(BOOL)playing key:(int)key octave:(int)octave;
- (void)setContinuousPadAudioSamplesLeft:(const float *)left right:(const float *)right frameCount:(int)frames sampleRate:(double)sampleRate;
- (void)clearContinuousPadAudioSamples;

// Native C++ multi-format bank loader & voice pool (SF2/SF3/SFZ/NPNO/NSMP/WAV/AIFF/FLAC/OGG/MP3)
// slot: @"piano:A", @"piano:B", @"strings:A", @"strings:B", @"synth:A", @"synth:B", @"organ:A"
- (NSDictionary<NSString *, id> *)loadNativeBankSyncFromPath:(NSString *)path slot:(NSString *)slot bank:(int)bank preset:(int)preset;
- (void)loadNativeBankAsyncFromPath:(NSString *)path slot:(NSString *)slot bank:(int)bank preset:(int)preset completion:(void (^)(NSDictionary<NSString *, id> *result))completion;
- (void)unloadNativeBankSlot:(NSString *)slot;
- (BOOL)hasNativeBankSlot:(NSString *)slot;
- (void)selectNativeBankPresetForSlot:(NSString *)slot bank:(int)bank preset:(int)preset;
- (NSArray<NSDictionary<NSString *, id> *> *)nativeBankPresetsForSlot:(NSString *)slot;
- (void)nativeBankNoteOnSlot:(NSString *)slot note:(int)note velocity:(int)vel NS_SWIFT_NAME(nativeBankNoteOnSlot(_:note:velocity:));
- (void)nativeBankNoteOffSlot:(NSString *)slot note:(int)note NS_SWIFT_NAME(nativeBankNoteOffSlot(_:note:));
- (void)nativeBankSustainSlot:(NSString *)slot down:(BOOL)down;
- (void)nativeBankBendSlot:(NSString *)slot semitones:(double)semis;
- (void)nativeBankModSlot:(NSString *)slot value:(double)value;
- (void)nativeBankAllOffSlot:(NSString *)slot NS_SWIFT_NAME(nativeBankAllOffSlot(_:));
- (void)reclaimRetiredNativeBanks;

// Routing & channel mask (real-time safe)
- (void)setDspRoute:(NSString *)instrument leftChannel:(int)chL rightChannel:(int)chR mono:(BOOL)mono muted:(BOOL)muted;
- (void)setOutputChannelMask:(uint32_t)mask;

// Shared C++17 Master & per-section FX chain
- (void)setFxParam:(NSString *)param numberValue:(double)value stringValue:(nullable NSString *)strValue section:(nullable NSString *)section layer:(nullable NSString *)layer;

// Real-time stereo & multi-channel render (safe for CoreAudio IO thread)
- (void)renderLeft:(float *)left right:(float *)right frameCount:(int)frames sampleRate:(double)sampleRate;
- (void)renderAudioBufferList:(AudioBufferList *)abl frameCount:(int)frames sampleRate:(double)sampleRate;
- (float)consumeMeterPeak;
- (float)consumeCpuLoad;

// Encrypted in-binary WebUI assets (no loose WebUI folder)
+ (nullable NSData *)embeddedWebUIDataForPath:(NSString *)path mimeType:(NSString * _Nullable * _Nullable)mimeOut;

// Nord backup/restore archive (.ns4b/.ns3fb/.ns3b/.ns2b/.ne6b/.ne5b/.nl4b) extractor
+ (NSDictionary<NSString *, id> *)extractNordBackupFromPath:(NSString *)backupPath outputDirectory:(NSString *)outputDir NS_SWIFT_NAME(extractNordBackup(fromPath:outputDirectory:));

// CoreAudio HAL device management
+ (NSArray<NSDictionary<NSString *, id> *> *)listOutputDevices;
+ (NSArray<NSDictionary<NSString *, id> *> *)listInputDevices;
+ (unsigned int)deviceIDForUID:(nullable NSString *)uid;
+ (unsigned int)inputDeviceIDForUID:(nullable NSString *)uid;
+ (BOOL)deviceExistsForUID:(nullable NSString *)uid isInput:(BOOL)isInput;
+ (unsigned int)defaultOutputDeviceID;
+ (unsigned int)defaultInputDeviceID;
+ (NSString *)deviceNameForDevice:(unsigned int)deviceID;
+ (NSArray<NSDictionary<NSString *, id> *> *)channelsForDevice:(unsigned int)deviceID isInput:(BOOL)isInput;
+ (NSArray<NSNumber *> *)supportedSampleRatesForDevice:(unsigned int)deviceID;
+ (NSArray<NSNumber *> *)supportedBufferSizesForDevice:(unsigned int)deviceID;
+ (NSDictionary<NSString *, id> *)deviceStatusForDevice:(unsigned int)deviceID isInput:(BOOL)isInput;
+ (int)bufferFrameSizeForDevice:(unsigned int)deviceID;
+ (int)setBufferFrameSize:(int)frames forDevice:(unsigned int)deviceID;
+ (double)sampleRateForDevice:(unsigned int)deviceID;
+ (double)setSampleRate:(double)sampleRate forDevice:(unsigned int)deviceID;

@end

NS_ASSUME_NONNULL_END
