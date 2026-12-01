import Foundation
import Speech

// Native Apple Silicon On-Device Speech-to-Text CLI
// Usage: mac_stt <audio.wav> [locale e.g. en-US or zh-CN]

guard CommandLine.arguments.count >= 2 else {
    fputs("Usage: mac_stt <wav_path> [locale]\n", stderr)
    exit(2)
}

let fileURL = URL(fileURLWithPath: CommandLine.arguments[1])
let localeId = CommandLine.arguments.count >= 3 ? CommandLine.arguments[2] : "en-US"

let authSem = DispatchSemaphore(value: 0)
var authStatus: SFSpeechRecognizerAuthorizationStatus = .notDetermined
SFSpeechRecognizer.requestAuthorization { status in
    authStatus = status
    authSem.signal()
}
_ = authSem.wait(timeout: .now() + 10.0)

guard authStatus == .authorized else {
    fputs("Speech recognition not authorized (\(authStatus.rawValue))\n", stderr)
    exit(3)
}

guard let recognizer = SFSpeechRecognizer(locale: Locale(identifier: localeId)) ?? SFSpeechRecognizer() else {
    fputs("Could not create SFSpeechRecognizer\n", stderr)
    exit(4)
}

let request = SFSpeechURLRecognitionRequest(url: fileURL)
if recognizer.supportsOnDeviceRecognition {
    request.requiresOnDeviceRecognition = true
}
request.shouldReportPartialResults = false

let doneSem = DispatchSemaphore(value: 0)
var finalTranscript = ""
var recError: Error?

let task = recognizer.recognitionTask(with: request) { result, error in
    if let result = result, result.isFinal {
        finalTranscript = result.bestTranscription.formattedString
        doneSem.signal()
    } else if let error = error {
        recError = error
        doneSem.signal()
    }
}

if doneSem.wait(timeout: .now() + 20.0) == .timedOut {
    task.cancel()
    fputs("Timed out\n", stderr)
    exit(5)
}

if let err = recError, finalTranscript.isEmpty {
    fputs("Error: \(err.localizedDescription)\n", stderr)
    exit(6)
}

print(finalTranscript)
