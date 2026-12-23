// Runs the helper's download path (SocketServer + FileTransferCoordinator)
// without Finder: in the real helper only a file promise that is being
// dropped somewhere starts a download, and that cannot be done headless.
//
// Every ANNOUNCE_DELAYED downloads all its files into --dir and is answered
// by one FILE_TRANSFER_PROGRESS with is_complete.

import Foundation

func argument(_ name: String) -> String {
    let arguments = CommandLine.arguments
    guard let index = arguments.firstIndex(of: name), index + 1 < arguments.count else {
        FileHandle.standardError.write(Data("usage: DownloadHost --socket <path> --dir <path>\n".utf8))
        exit(2)
    }
    return arguments[index + 1]
}

let server = SocketServer(socketPath: argument("--socket"))
let directory = URL(fileURLWithPath: argument("--dir"), isDirectory: true)
let coordinator = FileTransferCoordinator()

func download(_ announcement: Leviathan_ClipboardAnnouncement) {
    coordinator.registerAnnouncement(announcement)
    var remaining = announcement.files.count
    var firstError = ""
    for file in announcement.files {
        coordinator.startFileDownload(
            transferID: announcement.transferID,
            fileID: file.fileID,
            fileSize: file.fileSize,
            to: directory.appendingPathComponent(file.filename),
            parentProgress: Progress(totalUnitCount: 1)
        ) { error in
            // Always on the main queue.
            if let error, firstError.isEmpty { firstError = error.localizedDescription }
            remaining -= 1
            guard remaining == 0 else { return }
            var done = Leviathan_HelperFileTransferProgress()
            done.transferID = announcement.transferID
            done.isComplete = true
            done.success = firstError.isEmpty
            done.errorMessage = firstError
            var message = Leviathan_HelperMessage()
            message.type = .fileTransferProgress
            message.payload = .fileTransferProgress(done)
            server.send(message)
        }
    }
}

coordinator.sendMessage = { server.send($0) }
server.onMessage = { message in
    if message.type == .shutdown { exit(0) }
    switch message.payload {
    case .announcement(let announcement):
        DispatchQueue.main.async { download(announcement) }
    case .fileChunkData(let chunk):
        coordinator.handleChunkData(chunk)
    default:
        break
    }
}
server.onClientConnected = {
    var ready = Leviathan_HelperMessage()
    ready.type = .ready
    server.send(ready)
}
server.onClientDisconnected = { exit(0) }

do {
    try server.start()
} catch {
    FileHandle.standardError.write(Data("DownloadHost: \(error)\n".utf8))
    exit(1)
}
dispatchMain()
