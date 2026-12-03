// swift-tools-version: 5.9

import PackageDescription

let package = Package(
    name: "StickS3Mic",
    platforms: [
        .macOS(.v13),
    ],
    products: [
        .library(name: "StickS3MicCore", targets: ["StickS3MicCore"]),
        .executable(name: "StickS3Mic", targets: ["StickS3Mic"]),
    ],
    dependencies: [
        .package(url: "https://github.com/LebJe/TOMLKit.git", from: "0.6.0"),
    ],
    targets: [
        .target(
            name: "StickS3MicCore",
            dependencies: [
                .product(name: "TOMLKit", package: "TOMLKit"),
            ],
            path: "Sources/StickS3MicCore"
        ),
        .executableTarget(
            name: "StickS3Mic",
            dependencies: ["StickS3MicCore"],
            path: "Sources/StickS3Mic",
            exclude: ["Info.plist"],
            linkerSettings: [
                .unsafeFlags([
                    "-Xlinker", "-sectcreate",
                    "-Xlinker", "__TEXT",
                    "-Xlinker", "__info_plist",
                    "-Xlinker", "Sources/StickS3Mic/Info.plist",
                ])
            ]
        ),
        .testTarget(
            name: "StickS3MicTests",
            dependencies: ["StickS3MicCore"],
            path: "Tests/StickS3MicTests"
        ),
    ]
)
