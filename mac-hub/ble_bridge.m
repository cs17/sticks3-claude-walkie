#import <Foundation/Foundation.h>
#import <CoreBluetooth/CoreBluetooth.h>
#include <stdint.h>
#include <string.h>

static NSString *const kServiceUUID   = @"6E400001-B5A3-F393-E0A9-E50E24DCCA9E";
static NSString *const kRxCharUUID    = @"6E400002-B5A3-F393-E0A9-E50E24DCCA9E";
static NSString *const kCtrlTxUUID    = @"6E400003-B5A3-F393-E0A9-E50E24DCCA9E";
static NSString *const kAudioTxUUID   = @"6E400004-B5A3-F393-E0A9-E50E24DCCA9E";

static const int8_t IMA_INDEX_TABLE[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8
};

static const int16_t IMA_STEP_TABLE[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
    19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
};

static inline int16_t decodeAdpcmNibble(uint8_t nibble, int32_t *pred, int32_t *stepIdx) {
    int32_t step = IMA_STEP_TABLE[*stepIdx];
    int32_t vpdiff = step >> 3;
    if (nibble & 4) vpdiff += step;
    if (nibble & 2) vpdiff += (step >> 1);
    if (nibble & 1) vpdiff += (step >> 2);
    if (nibble & 8) *pred -= vpdiff;
    else *pred += vpdiff;
    if (*pred > 32767) *pred = 32767;
    else if (*pred < -32768) *pred = -32768;

    *stepIdx += IMA_INDEX_TABLE[nibble & 0x0F];
    if (*stepIdx < 0) *stepIdx = 0;
    else if (*stepIdx > 88) *stepIdx = 88;
    return (int16_t)(*pred);
}

static NSData *buildWavFromPcm(NSData *pcmData, uint32_t sampleRate) {
    uint32_t pcmBytes = (uint32_t)pcmData.length;
    uint32_t fileSize = pcmBytes + 36;
    uint32_t byteRate = sampleRate * 2;
    uint16_t blockAlign = 2;
    uint16_t bitsPerSample = 16;
    uint16_t channels = 1;
    uint16_t audioFormat = 1;
    uint32_t fmtChunkSize = 16;

    uint8_t hdr[44];
    memcpy(hdr + 0, "RIFF", 4);
    memcpy(hdr + 4, &fileSize, 4);
    memcpy(hdr + 8, "WAVEfmt ", 8);
    memcpy(hdr + 16, &fmtChunkSize, 4);
    memcpy(hdr + 20, &audioFormat, 2);
    memcpy(hdr + 22, &channels, 2);
    memcpy(hdr + 24, &sampleRate, 4);
    memcpy(hdr + 28, &byteRate, 4);
    memcpy(hdr + 32, &blockAlign, 2);
    memcpy(hdr + 34, &bitsPerSample, 2);
    memcpy(hdr + 36, "data", 4);
    memcpy(hdr + 40, &pcmBytes, 4);

    NSMutableData *wav = [NSMutableData dataWithCapacity:44 + pcmBytes];
    [wav appendBytes:hdr length:44];
    [wav appendData:pcmData];
    return wav;
}

@interface StickBleBridge : NSObject <CBCentralManagerDelegate, CBPeripheralDelegate>
@property (nonatomic, strong) CBCentralManager *central;
@property (nonatomic, strong) CBPeripheral *stick;
@property (nonatomic, strong) CBCharacteristic *rxChar;
@property (nonatomic, copy) NSString *hubBase;

@property (nonatomic, strong) NSMutableData *pcmStream;
@property (nonatomic, copy) NSString *activeMode;
@property (nonatomic, assign) int activeBat;
@property (nonatomic, assign) int activeOffline;
@property (nonatomic, assign) BOOL streamOpen;
- (void)sendLine:(NSString *)line;
@end

@implementation StickBleBridge

- (instancetype)init {
    if ((self = [super init])) {
        const char *env = getenv("STICKS3_HUB_URL");
        _hubBase = env ? [NSString stringWithUTF8String:env] : @"http://127.0.0.1:8765";
        _pcmStream = [NSMutableData data];
        _activeMode = @"walkie";
        _central = [[CBCentralManager alloc] initWithDelegate:self queue:dispatch_get_main_queue()];
        [self startStdinReader];
    }
    return self;
}

- (void)startStdinReader {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        char buf[1024];
        while (fgets(buf, sizeof(buf), stdin) != NULL) {
            NSString *s = [[NSString stringWithUTF8String:buf]
                stringByTrimmingCharactersInSet:[NSCharacterSet newlineCharacterSet]];
            if (s.length > 0) {
                dispatch_async(dispatch_get_main_queue(), ^{
                    [self sendLine:s];
                });
            }
        }
    });
}

// Each line ends with '\n'. The stick joins the chunks until it sees '\n'.
// Write-with-response keeps the chunks in order and makes sure that each one arrives.
- (void)sendLine:(NSString *)line {
    if (!self.stick || !self.rxChar) return;
    NSData *data = [[line stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding];
    NSUInteger maxLen = MIN((NSUInteger)180,
        MAX((NSUInteger)20, [self.stick maximumWriteValueLengthForType:CBCharacteristicWriteWithResponse]));
    for (NSUInteger off = 0; off < data.length; off += maxLen) {
        NSUInteger len = MIN(maxLen, data.length - off);
        [self.stick writeValue:[data subdataWithRange:NSMakeRange(off, len)]
             forCharacteristic:self.rxChar
                          type:CBCharacteristicWriteWithResponse];
    }
}

- (void)centralManagerDidUpdateState:(CBCentralManager *)central {
    if (central.state == CBManagerStatePoweredOn) {
        printf("[BLE] Scanning for StickS3-Claude...\n");
        fflush(stdout);
        [central scanForPeripheralsWithServices:@[[CBUUID UUIDWithString:kServiceUUID]] options:nil];
    }
}

- (void)centralManager:(CBCentralManager *)central
 didDiscoverPeripheral:(CBPeripheral *)peripheral
     advertisementData:(NSDictionary<NSString *,id> *)advertisementData
                  RSSI:(NSNumber *)RSSI {
    printf("[BLE] Found %s (RSSI %d) — connecting...\n",
           (peripheral.name ?: @"StickS3").UTF8String, RSSI.intValue);
    fflush(stdout);
    self.stick = peripheral;
    peripheral.delegate = self;
    [central stopScan];
    [central connectPeripheral:peripheral options:nil];
}

- (void)centralManager:(CBCentralManager *)central didConnectPeripheral:(CBPeripheral *)peripheral {
    printf("[BLE] Connected to StickS3-Claude (Zero-WiFi BLE Audio active)!\n");
    fflush(stdout);
    [peripheral discoverServices:@[[CBUUID UUIDWithString:kServiceUUID]]];
}

- (void)centralManager:(CBCentralManager *)central didDisconnectPeripheral:(CBPeripheral *)peripheral error:(NSError *)error {
    printf("[BLE] Disconnected from StickS3 — resuming low-power scan...\n");
    fflush(stdout);
    self.rxChar = nil;
    self.streamOpen = NO;
    [central scanForPeripheralsWithServices:@[[CBUUID UUIDWithString:kServiceUUID]] options:nil];
}

- (void)peripheral:(CBPeripheral *)peripheral didDiscoverServices:(NSError *)error {
    CBUUID *svcId = [CBUUID UUIDWithString:kServiceUUID];
    for (CBService *svc in peripheral.services) {
        if ([svc.UUID isEqual:svcId]) {
            [peripheral discoverCharacteristics:@[
                [CBUUID UUIDWithString:kRxCharUUID],
                [CBUUID UUIDWithString:kCtrlTxUUID],
                [CBUUID UUIDWithString:kAudioTxUUID]
            ] forService:svc];
        }
    }
}

- (void)peripheral:(CBPeripheral *)peripheral didDiscoverCharacteristicsForService:(CBService *)service error:(NSError *)error {
    CBUUID *rxId    = [CBUUID UUIDWithString:kRxCharUUID];
    CBUUID *ctrlId  = [CBUUID UUIDWithString:kCtrlTxUUID];
    CBUUID *audioId = [CBUUID UUIDWithString:kAudioTxUUID];
    for (CBCharacteristic *ch in service.characteristics) {
        if ([ch.UUID isEqual:rxId]) {
            self.rxChar = ch;
        } else if ([ch.UUID isEqual:ctrlId] || [ch.UUID isEqual:audioId]) {
            [peripheral setNotifyValue:YES forCharacteristic:ch];
        }
    }
}

- (void)handleAudioPacket:(NSData *)data {
    if (!self.streamOpen || data.length < 6) return;
    const uint8_t *bytes = (const uint8_t *)data.bytes;
    if (bytes[0] != 0xA1) return;

    int16_t pred16 = (int16_t)((uint16_t)bytes[2] | ((uint16_t)bytes[3] << 8));
    int32_t pred = pred16;
    int32_t stepIdx = bytes[4];
    if (stepIdx > 88) stepIdx = 88;

    size_t adpcmBytes = data.length - 5;
    int16_t pcmOut[640];
    size_t outSamples = 0;
    for (size_t i = 0; i < adpcmBytes && (outSamples + 2) <= 640; ++i) {
        uint8_t b = bytes[5 + i];
        pcmOut[outSamples++] = decodeAdpcmNibble(b & 0x0F, &pred, &stepIdx);
        pcmOut[outSamples++] = decodeAdpcmNibble((b >> 4) & 0x0F, &pred, &stepIdx);
    }
    [self.pcmStream appendBytes:pcmOut length:outSamples * sizeof(int16_t)];
}

- (void)finishAndPostVoice {
    if (!self.streamOpen || self.pcmStream.length < 1600) {
        self.streamOpen = NO;
        [self.pcmStream setLength:0];
        return;
    }
    NSData *wavData = buildWavFromPcm(self.pcmStream, 16000);
    NSString *mode = [self.activeMode copy];
    int bat = self.activeBat;
    int offline = self.activeOffline;
    self.streamOpen = NO;
    [self.pcmStream setLength:0];

    NSString *urlStr = [NSString stringWithFormat:@"%@/api/voice?mode=%@&bat=%d&offline=%d&wifi_ms=0",
                        self.hubBase, mode, bat, offline];
    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:urlStr]];
    req.HTTPMethod = @"POST";
    [req setValue:@"audio/wav" forHTTPHeaderField:@"Content-Type"];
    req.HTTPBody = wavData;

    [[[NSURLSession sharedSession] dataTaskWithRequest:req
                                     completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
        if (error || !data) return;
        NSString *transcript = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] ?: @"";
        if (transcript.length > 0 && !offline) {
            NSString *hdr = [mode isEqualToString:@"walkie"] ? @"SENT -> GHOSTTY" : @"SAVED -> CLAUDE";
            NSString *reply = [NSString stringWithFormat:@"TRANSCRIPT|%@|%@", hdr, transcript];
            dispatch_async(dispatch_get_main_queue(), ^{
                [self sendLine:reply];
            });
        }
    }] resume];
}

- (void)peripheral:(CBPeripheral *)peripheral didUpdateValueForCharacteristic:(CBCharacteristic *)characteristic error:(NSError *)error {
    if (!characteristic.value) return;
    CBUUID *audioId = [CBUUID UUIDWithString:kAudioTxUUID];
    if ([characteristic.UUID isEqual:audioId]) {
        [self handleAudioPacket:characteristic.value];
        return;
    }

    NSString *str = [[NSString alloc] initWithData:characteristic.value encoding:NSUTF8StringEncoding];
    if (!str) return;
    printf("[BLE] Ctrl: %s\n", str.UTF8String);
    fflush(stdout);

    if ([str hasPrefix:@"VSTART|"]) {
        NSArray<NSString *> *parts = [str componentsSeparatedByString:@"|"];
        self.activeMode = (parts.count >= 2) ? parts[1] : @"walkie";
        self.activeBat = (parts.count >= 3) ? parts[2].intValue : -1;
        self.activeOffline = (parts.count >= 4) ? parts[3].intValue : 0;
        [self.pcmStream setLength:0];
        self.streamOpen = YES;
    } else if ([str hasPrefix:@"VEND|"]) {
        [self finishAndPostVoice];
    } else if ([str hasPrefix:@"VCANCEL"]) {
        self.streamOpen = NO;
        [self.pcmStream setLength:0];
    } else if ([str hasPrefix:@"CMD|CTRL_C"]) {
        NSURL *url = [NSURL URLWithString:[NSString stringWithFormat:@"%@/api/panic", self.hubBase]];
        NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
        req.HTTPMethod = @"POST";
        [[[NSURLSession sharedSession] dataTaskWithRequest:req] resume];
    }
}

@end

int main(int argc, const char * argv[]) {
    @autoreleasepool {
        StickBleBridge *bridge = [[StickBleBridge alloc] init];
        (void)bridge;
        [[NSRunLoop mainRunLoop] run];
    }
    return 0;
}
