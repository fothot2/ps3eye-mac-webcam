// SPDX-License-Identifier: GPL-3.0-or-later
//
// Troubleshooting tool: reads "OBS Virtual Camera" the way a video app does and prints frame size and
// brightness, then saves one frame to vcam_frame.png. Build and run: make vcam_probe && ./vcam_probe
// OBS's placeholder logo reads about 47; a live PS3 Eye picture is usually much brighter.
import AVFoundation
import CoreImage
import CoreVideo

final class Sink: NSObject, AVCaptureVideoDataOutputSampleBufferDelegate {
    var n = 0
    func captureOutput(_ o: AVCaptureOutput, didOutput sb: CMSampleBuffer, from c: AVCaptureConnection) {
        n += 1
        guard n % 15 == 0, let pb = CMSampleBufferGetImageBuffer(sb) else { return }
        CVPixelBufferLockBaseAddress(pb, .readOnly)
        let w = CVPixelBufferGetWidth(pb), h = CVPixelBufferGetHeight(pb), row = CVPixelBufferGetBytesPerRow(pb)
        var sum = 0, cnt = 0
        if let base = CVPixelBufferGetBaseAddress(pb)?.assumingMemoryBound(to: UInt8.self) {
            // Sample the green channel of the centre half, skipping pillarbox bars.
            for y in stride(from: 0, to: h, by: 16) {
                for x in stride(from: w / 4, to: w * 3 / 4, by: 16) { sum += Int(base[y * row + x * 4 + 1]); cnt += 1 }
            }
        }
        CVPixelBufferUnlockBaseAddress(pb, .readOnly)
        if n == 90 {
            try? CIContext().writePNGRepresentation(of: CIImage(cvPixelBuffer: pb), to: URL(fileURLWithPath: "vcam_frame.png"),
                                                    format: .RGBA8, colorSpace: CGColorSpaceCreateDeviceRGB())
        }
        print("frame \(n): \(w)x\(h) brightness \(cnt > 0 ? sum / cnt : -1)")
    }
}

let devs = AVCaptureDevice.DiscoverySession(deviceTypes: [.external], mediaType: .video, position: .unspecified).devices
guard let dev = devs.first(where: { $0.localizedName == "OBS Virtual Camera" }) else {
    print("OBS Virtual Camera not found. Cameras seen: \(devs.map(\.localizedName))")
    exit(1)
}

// Without camera permission macOS hands out black frames, which would make this probe lie.
let sem = DispatchSemaphore(value: 0)
var granted = false
AVCaptureDevice.requestAccess(for: .video) { granted = $0; sem.signal() }
sem.wait()
if !granted {
    print("No camera permission. Allow your terminal in System Settings > Privacy & Security > Camera, then rerun.")
    exit(1)
}

let session = AVCaptureSession()
session.addInput(try AVCaptureDeviceInput(device: dev))
let out = AVCaptureVideoDataOutput()
out.videoSettings = [kCVPixelBufferPixelFormatTypeKey as String: kCVPixelFormatType_32BGRA]
let sink = Sink()
out.setSampleBufferDelegate(sink, queue: DispatchQueue(label: "probe"))
session.addOutput(out)
session.startRunning()
Thread.sleep(forTimeInterval: 4)
session.stopRunning()
print("total frames: \(sink.n)\(sink.n >= 90 ? ", saved vcam_frame.png" : "")")
