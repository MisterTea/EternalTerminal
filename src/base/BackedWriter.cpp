#include "BackedWriter.hpp"

#include <cstdint>

namespace et {
BackedWriter::BackedWriter(std::shared_ptr<SocketHandler> socketHandler_,
                           std::shared_ptr<CryptoHandler> cryptoHandler_,
                           int socketFd_)
    : socketHandler(socketHandler_),
      cryptoHandler(cryptoHandler_),
      socketFd(socketFd_),
      backupSize(0),
      disconnectedBytes(0),
      disconnectedPackets(0),
      sequenceNumber(0) {}

BackedWriterWriteState BackedWriter::write(Packet packet) {
  // If recover started, Wait until finished
  lock_guard<std::mutex> guard(recoverMutex);

  // If no socket and the data buffered since the disconnect exceeds the
  // limit, signal caller to wait
  const int64_t projectedBytes =
      packetMemoryBytes(packet.length() + crypto_secretbox_MACBYTES);
  if (socketFd < 0 &&
      disconnectedBytes + projectedBytes > DISCONNECT_BUFFER_BYTES) {
    return BackedWriterWriteState::SKIPPED;
  }

  // Always encrypt and buffer first, even if no socket.
  // This allows data to be recovered on reconnect.
  packet.encrypt(cryptoHandler);
  const int64_t entryBytes = packetMemoryBytes(packet);

  // Backup the buffer
  backupBuffer.push_front(packet);
  backupSize += entryBytes;
  sequenceNumber++;
  // Cleanup old values (only when connected - never drop data when
  // disconnected)
  while (socketFd >= 0 && backupSize > MAX_BACKUP_BYTES) {
    backupSize -= packetMemoryBytes(backupBuffer.back());
    backupBuffer.pop_back();
  }

  // If no socket, data is buffered for later recovery
  if (socketFd < 0) {
    disconnectedBytes += entryBytes;
    disconnectedPackets++;
    return BackedWriterWriteState::BUFFERED_ONLY;
  }

  return sendPacket(packet);
}

BackedWriterWriteState BackedWriter::sendPacket(const Packet& packet) {
  // Size before we add the header
  int messageSize = packet.length();

  messageSize = htonl(messageSize);
  string s = string("0000") + packet.serialize();
  if (int64_t(packet.length()) != int64_t(s.length()) - 4) {
    STFATAL << "Packet header size is invalid: " << packet.length()
            << " != " << (s.length() - 4);
  }
  memcpy(&s[0], &messageSize, sizeof(int));

  size_t bytesWritten = 0;
  size_t count = s.length();
  VLOG(2) << "Message length with header: " << count;

  while (true) {
    // We have a socket, let us try to use it.
    if (socketFd < 0) {
      return BackedWriterWriteState::WROTE_WITH_FAILURE;
    }
    ssize_t result = socketHandler->write(
        socketFd, ((char*)&s[0]) + bytesWritten, count - bytesWritten);
    if (result >= 0) {
      bytesWritten += result;
      if (bytesWritten == count) {
        return BackedWriterWriteState::SUCCESS;
      }
      std::this_thread::sleep_for(std::chrono::microseconds(1000));
    } else {
      // Error, we do not know how many bytes were written but it
      // does not matter because the reader is going to have to
      // reconnect anyways.  The important thing is for the caller to
      // think that the bytes were written and not call again.
      return BackedWriterWriteState::WROTE_WITH_FAILURE;
    }
  }
}

vector<std::string> BackedWriter::recover(int64_t lastValidSequenceNumber) {
  if (socketFd >= 0) {
    throw std::runtime_error("Cannot recover when the fd is still alive");
  }
  VLOG(1) << int64_t(this) << ": Manually locking recover mutex!";

  int64_t messagesToRecover = sequenceNumber - lastValidSequenceNumber;
  if (messagesToRecover < 0) {
    // Attacker-controlled sequence numbers must not abort the process.
    throw std::runtime_error(
        "Invalid recovery sequence: client is ahead of server");
  }
  if (messagesToRecover == 0) {
    return vector<std::string>();
  }
  VLOG(1) << int64_t(this) << ": Recovering " << messagesToRecover
          << " Messages";
  int64_t messagesSeen = 0;
  vector<string> retval;
  for (auto it = backupBuffer.begin(); it != backupBuffer.end(); ++it) {
    retval.push_back(it->serialize());
    messagesSeen++;
    if (messagesSeen == messagesToRecover) {
      reverse(retval.begin(), retval.end());
      return retval;
    }
  }
  throw std::runtime_error("Client is too far behind server.");
}

void BackedWriter::reattach(int oldSocketFd) {
  lock_guard<std::mutex> guard(recoverMutex);
  socketFd = oldSocketFd;
  // Nothing trims while detached, so the newest disconnectedPackets entries
  // at the front of the backup are exactly the unsent ones.
  int64_t unsent = min(disconnectedPackets, int64_t(backupBuffer.size()));
  disconnectedBytes = 0;
  disconnectedPackets = 0;
  for (int64_t i = unsent - 1; i >= 0; i--) {
    if (sendPacket(backupBuffer[i]) != BackedWriterWriteState::SUCCESS) {
      // The socket is dead after all; the peer's reconnect replays the
      // rest from the backup.
      break;
    }
  }
}

void BackedWriter::revive(int newSocketFd) {
  socketFd = newSocketFd;
  disconnectedBytes = 0;
  disconnectedPackets = 0;
  // Trim as a connected write would, so a quick reconnect and disconnect
  // cannot stack another disconnect buffer on an untrimmed backup.
  while (backupSize > MAX_BACKUP_BYTES) {
    backupSize -= packetMemoryBytes(backupBuffer.back());
    backupBuffer.pop_back();
  }
}

void BackedWriter::reset(const string& salt) {
  backupBuffer.clear();
  backupSize = 0;
  disconnectedBytes = 0;
  disconnectedPackets = 0;
  sequenceNumber = 0;
  cryptoHandler->rekey(salt);
}
}  // namespace et
