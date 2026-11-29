// swift-tools-version: 5.9
import PackageDescription

let package = Package(
    name: "WAMKit",
    platforms: [.macOS("26.0")],
    products: [
        .library(name: "WAMKit", targets: ["WAMKit"]),
        .library(name: "WAMKitSwift", targets: ["WAMKitSwift"]),
        .executable(name: "WAMKitSwiftHost", targets: ["WAMKitSwiftHost"]),
        .executable(name: "WAMKitSwiftCheck", targets: ["WAMKitSwiftCheck"])
    ],
    targets: [
        .binaryTarget(name: "WAMKit", path: "build/WAMKit.xcframework"),
        .target(name: "WAMKitSwift", dependencies: ["WAMKit"], path: "src/wamkit/swift"),
        .executableTarget(name: "WAMKitSwiftHost", dependencies: ["WAMKitSwift"],
                          path: "examples/WAMKitSwiftHost"),
        .executableTarget(name: "WAMKitSwiftCheck", dependencies: ["WAMKitSwift"],
                          path: "tests/wamkit_swift_check")
    ]
)
