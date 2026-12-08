// swift-tools-version:5.8
import PackageDescription

let package = Package(
    name: "AudioAngel",
    platforms: [.macOS(.v13)],
    products: [
        .executable(name: "AudioAngel", targets: ["AudioAngel"]),
    ],
    targets: [
        // libsamplerate, vendored (BSD 2-clause). Only the fastest sinc converter is built.
        .target(
            name: "SampleRate",
            exclude: ["COPYING", "README.md"],
            cSettings: [.define("HAVE_CONFIG_H"), .define("NDEBUG")]
        ),
        // Real-time mixing engine. Plain C: no allocation, no locks, no Swift runtime on the audio thread.
        .target(
            name: "RouterCore",
            dependencies: ["SampleRate"],
            linkerSettings: [.linkedFramework("CoreAudio")]
        ),
        // SwiftUI app + Core Audio device/aggregate management.
        .executableTarget(
            name: "AudioAngel",
            dependencies: ["RouterCore"],
            linkerSettings: [
                .linkedFramework("CoreAudio"),
                .linkedFramework("AVFoundation"),
                .linkedFramework("AppKit"),
            ]
        ),
        // Deterministic tests for the mixing engine (runs without any audio hardware).
        .executableTarget(
            name: "RouterCoreSelfTest",
            dependencies: ["RouterCore"]
        ),
        // Clock-drift soak test for the resampling ports (simulated devices, no hardware).
        .executableTarget(
            name: "DriftSim",
            dependencies: ["RouterCore"]
        ),
    ]
)
