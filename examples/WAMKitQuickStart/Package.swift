// swift-tools-version: 5.9
// A minimal SwiftUI app consuming the staged WAMKit Swift package from outside.
// WAMKIT_PACKAGE names that package's directory (see docs/wamkit/README.md).
import Foundation
import PackageDescription

let wamkit = Context.environment["WAMKIT_PACKAGE"] ?? "../../build/wamkit-swift-package"

let package = Package(
    name: "WAMKitQuickStart",
    platforms: [.macOS("26.0")],
    dependencies: [.package(path: wamkit)],
    targets: [
        .executableTarget(name: "WAMKitQuickStart", dependencies: [
            .product(name: "WAMKitSwift", package: URL(fileURLWithPath: wamkit).lastPathComponent.lowercased())
        ])
    ]
)
