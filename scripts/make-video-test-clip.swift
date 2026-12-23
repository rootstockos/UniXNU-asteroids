// SPDX-License-Identifier: BSD-2-Clause-Patent
// A short H.264 or HEVC clip made on the Mac for the decode tests (package/VideoDecodeTest.cpp, video=4, and package/VtPlay.m): a drawn
// moving picture encoded by VideoToolbox (B pictures, a key frame every 24) and decoded again there for the expected pictures. Decoding
// is exact in both, so the VPU's NV12 pictures must have the same checksums. Nothing recorded or downloaded goes in.
//
// usage: xcrun swift make-video-test-clip.swift OUTPUT [width height pictures [hevc]]
// OUTPUT, little endian u32: "IRV2", "avc1" or "hvc1", width, height, count; count times the size of access unit i (decode order), the
// number of its picture in display order, and the CRC-32 of picture i (display order: the visible luma rows, then the visible chroma
// rows); then the access units in Annex B form, every start code four bytes.
import CoreMedia
import CoreVideo
import Foundation
import VideoToolbox

func die(_ text: String) -> Never { FileHandle.standardError.write((text + "\n").data(using: .utf8)!); exit(1) }
let arguments = CommandLine.arguments
guard [2, 5, 6].contains(arguments.count) else { die("usage: make-video-test-clip.swift OUTPUT [width height pictures [hevc]]") }
let hevc = arguments.count == 6 && arguments[5] == "hevc"
let width = arguments.count >= 5 ? Int(arguments[2])! : 640
let height = arguments.count >= 5 ? Int(arguments[3])! : 360
let count = arguments.count >= 5 ? Int(arguments[4])! : 60

let crcTable: [UInt32] = (0..<256).map { i in (0..<8).reduce(UInt32(i)) { c, _ in c & 1 == 1 ? 0xedb88320 ^ (c >> 1) : c >> 1 } }
struct Crc {
    var value: UInt32 = 0xffffffff
    mutating func add(_ p: UnsafePointer<UInt8>, _ n: Int) { for i in 0..<n { value = crcTable[Int((value ^ UInt32(p[i])) & 0xff)] ^ (value >> 8) } }
    var result: UInt32 { ~value }
}
func checksum(_ picture: CVPixelBuffer) -> UInt32 {
    CVPixelBufferLockBaseAddress(picture, .readOnly)
    defer { CVPixelBufferUnlockBaseAddress(picture, .readOnly) }
    var crc = Crc()
    for plane in 0..<2 {
        let base = CVPixelBufferGetBaseAddressOfPlane(picture, plane)!.assumingMemoryBound(to: UInt8.self)
        let stride = CVPixelBufferGetBytesPerRowOfPlane(picture, plane)
        for y in 0..<(plane == 0 ? height : height / 2) { crc.add(base + y * stride, width) }
    }
    return crc.result
}
let format = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
func draw(_ t: Int) -> CVPixelBuffer {
    var made: CVPixelBuffer?
    CVPixelBufferCreate(nil, width, height, format, [kCVPixelBufferIOSurfacePropertiesKey: [:]] as CFDictionary, &made)
    let picture = made!
    CVPixelBufferLockBaseAddress(picture, [])
    let luma = CVPixelBufferGetBaseAddressOfPlane(picture, 0)!.assumingMemoryBound(to: UInt8.self), ls = CVPixelBufferGetBytesPerRowOfPlane(picture, 0)
    let chroma = CVPixelBufferGetBaseAddressOfPlane(picture, 1)!.assumingMemoryBound(to: UInt8.self), cs = CVPixelBufferGetBytesPerRowOfPlane(picture, 1)
    let bx = (t * 7) % (width - 96), by = (t * 5) % (height - 96)
    for y in 0..<height { for x in 0..<width {
        var v = 40 + (x + t * 3) * 150 / width + ((x / 16 + y / 16 + t / 8) & 1) * 24
        if x >= bx && x < bx + 96 && y >= by && y < by + 96 { v = 200 - ((x ^ y) & 31) }
        luma[y * ls + x] = UInt8(max(16, min(235, v)))
    } }
    for y in 0..<height / 2 { for x in 0..<width / 2 {
        chroma[y * cs + 2 * x] = UInt8(16 + ((x * 2 + t * 4) * 200 / width) % 224)
        chroma[y * cs + 2 * x + 1] = UInt8(16 + ((y * 2 + t * 2) * 200 / height) % 224)
    } }
    CVPixelBufferUnlockBaseAddress(picture, [])
    return picture
}

var encoder: VTCompressionSession?
guard VTCompressionSessionCreate(allocator: nil, width: Int32(width), height: Int32(height), codecType: hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264,
    encoderSpecification: nil, imageBufferAttributes: nil, compressedDataAllocator: nil, outputCallback: nil, refcon: nil,
    compressionSessionOut: &encoder) == noErr, let encoder else { die("no encoder") }
for (key, value) in [(kVTCompressionPropertyKey_ProfileLevel, (hevc ? kVTProfileLevel_HEVC_Main_AutoLevel : kVTProfileLevel_H264_High_AutoLevel) as CFTypeRef),
                     (kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanTrue), (kVTCompressionPropertyKey_MaxKeyFrameInterval, 24 as CFNumber),
                     (kVTCompressionPropertyKey_AverageBitRate, 1_500_000 as CFNumber), (kVTCompressionPropertyKey_ExpectedFrameRate, 30 as CFNumber)] {
    VTSessionSetProperty(encoder, key: key, value: value)
}
var samples = [CMSampleBuffer]()
let lock = NSLock()
for t in 0..<count {
    VTCompressionSessionEncodeFrame(encoder, imageBuffer: draw(t), presentationTimeStamp: CMTime(value: CMTimeValue(t), timescale: 30),
        duration: CMTime(value: 1, timescale: 30), frameProperties: nil, infoFlagsOut: nil) { status, _, sample in
        guard status == noErr, let sample else { die("encoding failed: \(status)") }
        lock.lock(); samples.append(sample); lock.unlock()
    }
}
VTCompressionSessionCompleteFrames(encoder, untilPresentationTimeStamp: .invalid)
guard samples.count == count else { die("\(samples.count) of \(count) pictures encoded") }

let start: [UInt8] = [0, 0, 0, 1]
var units = [Data](), shown = [UInt32]()
var reordered = 0
for sample in samples {
    var unit = Data()
    let description = CMSampleBufferGetFormatDescription(sample)!
    let attachments = CMSampleBufferGetSampleAttachmentsArray(sample, createIfNecessary: false) as? [[CFString: Any]]
    if !(attachments?.first?[kCMSampleAttachmentKey_NotSync] as? Bool ?? false) {
        for i in 0..<(hevc ? 3 : 2) {
            var p: UnsafePointer<UInt8>?, n = 0
            (hevc ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex : CMVideoFormatDescriptionGetH264ParameterSetAtIndex)(description, i, &p,
                &n, nil, nil)
            unit.append(contentsOf: start); unit.append(p!, count: n)
        }
    }
    let block = CMSampleBufferGetDataBuffer(sample)!
    var bytes = [UInt8](repeating: 0, count: CMBlockBufferGetDataLength(block))
    CMBlockBufferCopyDataBytes(block, atOffset: 0, dataLength: bytes.count, destination: &bytes)
    var at = 0
    while at + 4 <= bytes.count {
        let n = bytes[at..<at + 4].reduce(0) { $0 << 8 | Int($1) }
        unit.append(contentsOf: start); unit.append(contentsOf: bytes[at + 4..<at + 4 + n])
        at += 4 + n
    }
    if CMSampleBufferGetPresentationTimeStamp(sample).value != CMTimeValue(units.count) { reordered += 1 }
    units.append(unit)
    shown.append(UInt32(CMSampleBufferGetPresentationTimeStamp(sample).value))
}

var decoder: VTDecompressionSession?
guard VTDecompressionSessionCreate(allocator: nil, formatDescription: CMSampleBufferGetFormatDescription(samples[0])!, decoderSpecification: nil,
    imageBufferAttributes: [kCVPixelBufferPixelFormatTypeKey: format] as CFDictionary, outputCallback: nil,
    decompressionSessionOut: &decoder) == noErr, let decoder else { die("no decoder") }
var sums = [UInt32?](repeating: nil, count: count)
for sample in samples {
    VTDecompressionSessionDecodeFrame(decoder, sampleBuffer: sample, flags: [], infoFlagsOut: nil) { status, _, picture, time, _ in
        guard status == noErr, let picture else { die("decoding failed: \(status)") }
        let sum = checksum(picture)
        lock.lock(); sums[Int(time.convertScale(30, method: .default).value)] = sum; lock.unlock()
    }
}
VTDecompressionSessionWaitForAsynchronousFrames(decoder)
guard !sums.contains(where: { $0 == nil }) else { die("a picture was not decoded") }

var file = Data((hevc ? "IRV2hvc1" : "IRV2avc1").utf8)
func put(_ v: UInt32) { withUnsafeBytes(of: v.littleEndian) { file.append(contentsOf: $0) } }
put(UInt32(width)); put(UInt32(height)); put(UInt32(count))
for i in 0..<count { put(UInt32(units[i].count)); put(shown[i]); put(sums[i]!) }
for unit in units { file.append(unit) }
try! file.write(to: URL(fileURLWithPath: arguments[1]))
print("\(count) pictures of \(width)x\(height), \(reordered) out of display order, \(file.count) bytes, \(Set(sums.map { $0! }).count) different checksums")
