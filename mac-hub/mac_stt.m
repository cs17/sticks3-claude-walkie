#import <Foundation/Foundation.h>
#import <Speech/Speech.h>

int main(int argc, const char * argv[]) {
    @autoreleasepool {
        if (argc < 2) {
            fprintf(stderr, "Usage: mac_stt <wav_path> [locale]\n");
            return 2;
        }
        NSString *path = [NSString stringWithUTF8String:argv[1]];
        NSString *localeStr = (argc >= 3) ? [NSString stringWithUTF8String:argv[2]] : @"en-US";
        NSURL *fileURL = [NSURL fileURLWithPath:path];

        dispatch_semaphore_t authSem = dispatch_semaphore_create(0);
        __block SFSpeechRecognizerAuthorizationStatus authStatus = SFSpeechRecognizerAuthorizationStatusNotDetermined;
        [SFSpeechRecognizer requestAuthorization:^(SFSpeechRecognizerAuthorizationStatus status) {
            authStatus = status;
            dispatch_semaphore_signal(authSem);
        }];
        dispatch_semaphore_wait(authSem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(10 * NSEC_PER_SEC)));

        if (authStatus != SFSpeechRecognizerAuthorizationStatusAuthorized) {
            fprintf(stderr, "Speech recognition not authorized (%ld)\n", (long)authStatus);
            return 3;
        }

        NSLocale *loc = [NSLocale localeWithLocaleIdentifier:localeStr];
        SFSpeechRecognizer *rec = [[SFSpeechRecognizer alloc] initWithLocale:loc];
        if (!rec) rec = [[SFSpeechRecognizer alloc] init];
        if (!rec) {
            fprintf(stderr, "Failed to init SFSpeechRecognizer\n");
            return 4;
        }

        SFSpeechURLRecognitionRequest *req = [[SFSpeechURLRecognitionRequest alloc] initWithURL:fileURL];
        if (rec.supportsOnDeviceRecognition) {
            req.requiresOnDeviceRecognition = YES;
        }
        req.shouldReportPartialResults = NO;

        dispatch_semaphore_t doneSem = dispatch_semaphore_create(0);
        __block NSString *finalText = @"";
        __block NSError *recErr = nil;

        SFSpeechRecognitionTask *task = [rec recognitionTaskWithRequest:req resultHandler:^(SFSpeechRecognitionResult *result, NSError *error) {
            if (result && result.isFinal) {
                finalText = result.bestTranscription.formattedString ?: @"";
                dispatch_semaphore_signal(doneSem);
            } else if (error) {
                recErr = error;
                dispatch_semaphore_signal(doneSem);
            }
        }];

        long waited = dispatch_semaphore_wait(doneSem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(20 * NSEC_PER_SEC)));
        if (waited != 0) {
            [task cancel];
            fprintf(stderr, "Speech recognition timed out\n");
            return 5;
        }
        if (recErr && finalText.length == 0) {
            fprintf(stderr, "Error: %s\n", recErr.localizedDescription.UTF8String);
            return 6;
        }

        printf("%s\n", finalText.UTF8String);
    }
    return 0;
}
