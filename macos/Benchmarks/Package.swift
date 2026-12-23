// swift-tools-version: 5.9

import PackageDescription

// Built by build.sh, which copies the generated protobuf code and the helper
// sources the download host needs next to these. A package of its own, so
// nothing here can end up in the helper or in its universal build.
let package = Package(
    name: "HelperBenchmarks",
    platforms: [
        .macOS(.v13)
    ],
    dependencies: [
        // Same pin as ../Package.swift.
        .package(url: "https://github.com/apple/swift-protobuf.git", exact: "1.34.1"),
    ],
    targets: [
        .executableTarget(
            name: "HelperBench",
            dependencies: [.product(name: "SwiftProtobuf", package: "swift-protobuf")]
        ),
        .executableTarget(
            name: "DownloadHost",
            dependencies: [.product(name: "SwiftProtobuf", package: "swift-protobuf")]
        ),
    ]
)
