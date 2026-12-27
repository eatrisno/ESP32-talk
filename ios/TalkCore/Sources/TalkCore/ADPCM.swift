// IMA/DVI ADPCM, 4 bits per sample: bit-exact with lib/wt_core/src/adpcm.cpp in the firmware.
// Low nibble = first sample of each pair.

public struct ADPCMState: Equatable {
    public var predictor: Int16
    public var index: Int8

    public init(predictor: Int16 = 0, index: Int8 = 0) {
        self.predictor = predictor
        self.index = index
    }
}

public enum ADPCM {
    static let indexTable: [Int] = [-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8]
    static let stepTable: [Int32] = [
        7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23,
        25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80,
        88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279,
        307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963,
        1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327,
        3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487,
        12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
    ]

    @inline(__always)
    static func step(_ code: UInt8, _ st: inout ADPCMState) {
        let s = stepTable[Int(st.index)]
        var diff = s >> 3
        if code & 4 != 0 { diff += s }
        if code & 2 != 0 { diff += s >> 1 }
        if code & 1 != 0 { diff += s >> 2 }
        var p = Int32(st.predictor) + (code & 8 != 0 ? -diff : diff)
        if p > 32767 { p = 32767 }
        if p < -32768 { p = -32768 }
        st.predictor = Int16(p)
        let idx = Int(st.index) + indexTable[Int(code)]
        st.index = Int8(idx < 0 ? 0 : (idx > 88 ? 88 : idx))
    }

    @inline(__always)
    static func encodeOne(_ x: Int16, _ st: inout ADPCMState) -> UInt8 {
        var s = stepTable[Int(st.index)]
        var diff = Int32(x) - Int32(st.predictor)
        var code: UInt8 = 0
        if diff < 0 {
            code = 8
            diff = -diff
        }
        if diff >= s { code |= 4; diff -= s }
        s >>= 1
        if diff >= s { code |= 2; diff -= s }
        s >>= 1
        if diff >= s { code |= 1 }
        step(code, &st)  // the encoder tracks exactly what the decoder will reconstruct
        return code
    }

    /// Encodes pairs of samples into bytes (an odd last sample is dropped).
    public static func encode(_ samples: [Int16], state: inout ADPCMState) -> [UInt8] {
        var out = [UInt8]()
        out.reserveCapacity(samples.count / 2)
        var i = 0
        while i + 1 < samples.count {
            let lo = encodeOne(samples[i], &state)
            let hi = encodeOne(samples[i + 1], &state)
            out.append((hi << 4) | lo)
            i += 2
        }
        return out
    }

    /// Decodes every byte into two samples.
    public static func decode(_ bytes: [UInt8], state: inout ADPCMState) -> [Int16] {
        var out = [Int16]()
        out.reserveCapacity(bytes.count * 2)
        for b in bytes {
            step(b & 0x0F, &state)
            out.append(state.predictor)
            step(b >> 4, &state)
            out.append(state.predictor)
        }
        return out
    }
}
