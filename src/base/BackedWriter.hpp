#ifndef __ET_BACKED_WRITER__
#define __ET_BACKED_WRITER__

#include "CryptoHandler.hpp"
#include "Headers.hpp"
#include "Packet.hpp"
#include "SocketHandler.hpp"

namespace et {
/**
 * @brief Describes whether a write succeeded, was skipped, or partially lost
 * data.
 */
enum class BackedWriterWriteState {
  /** @brief Write attempt skipped because no socket is available. */
  SKIPPED = 0,  //
  /** @brief All bytes were transmitted successfully. */
  SUCCESS = 1,
  /** @brief Some bytes were written but the socket failed before completion. */
  WROTE_WITH_FAILURE = 2,
  /** @brief Packet was buffered but no socket available to send. */
  BUFFERED_ONLY = 3
};

/**
 * @brief Writes packets to a socket while maintaining an in-memory backup for
 * recovery.
 */
class BackedWriter {
 public:
  /** @brief Maximum bytes to buffer for recovery (64MB). */
  static const int64_t MAX_BACKUP_BYTES = 64 * 1024 * 1024;
  /** @brief Max bytes buffered while disconnected before blocking (64MB). */
  static const int64_t DISCONNECT_BUFFER_BYTES = 64 * 1024 * 1024;
  /**
   * @brief Estimated per-entry container and allocator overhead in
   * backupBuffer.
   *
   * Encrypted payloads always include the 16-byte secretbox MAC, which exceeds
   * libstdc++'s 15-byte SSO buffer and forces a heap allocation per packet.
   * Accounting for this keeps actual RSS within MAX_BACKUP_BYTES even under
   * streams of small packets (e.g. keepalives and interactive echoes).
   */
  static constexpr int64_t PACKET_OVERHEAD_BYTES =
      static_cast<int64_t>(sizeof(Packet)) + 16;

  /** @brief Estimated memory footprint (bytes) of one queued packet. */
  static int64_t packetMemoryBytes(int64_t wireLength) {
    return wireLength + PACKET_OVERHEAD_BYTES;
  }

  /** @brief Estimated memory footprint (bytes) of a stored Packet. */
  static int64_t packetMemoryBytes(const Packet& packet) {
    return packetMemoryBytes(packet.length());
  }

  /**
   * @brief Creates a writer bound to a socket and crypto pair.
   * @param socketFd Initial socket fd (-1 if not yet connected)
   */
  BackedWriter(shared_ptr<SocketHandler> socketHandler,
               shared_ptr<CryptoHandler> cryptoHandler, int socketFd);

  /**
   * @brief Encrypts and transmits the packet while keeping a backup copy.
   * @return State describing whether bytes were fully sent or buffered for
   * recovery.
   */
  BackedWriterWriteState write(Packet packet);

  /**
   * @brief Returns serialized packets that the remote side still needs after
   * reconnect.
   * @param lastValidSequenceNumber Sequence number acknowledged by the remote
   * peer.
   */
  vector<std::string> recover(int64_t lastValidSequenceNumber);
  // Restart at sequence 0 under a new epoch salt. Hold the recover mutex.
  void reset(const string& salt);

  /**
   * @brief Points the writer at a new socket fd so writes can resume.
   */
  void revive(int newSocketFd);

  /**
   * @brief Restores a socket invalidated by invalidateSocket() after a
   * failed recovery, sending the packets buffered while it was detached.
   * The peer never saw them, and skipping them would desynchronise its
   * sequence and nonce from ours.
   */
  void reattach(int oldSocketFd);

  /**
   * @brief Returns true when writing `bytes` more will not block the caller:
   * either a socket is attached or the disconnect buffer still has room.
   */
  bool hasBufferCapacity(int64_t bytes) {
    lock_guard<std::mutex> guard(recoverMutex);
    return socketFd >= 0 ||
           disconnectedBytes + bytes <= DISCONNECT_BUFFER_BYTES;
  }

  /**
   * @brief Mutex guarding recovery operations so callers can hold it when
   * needed.
   */
  mutex& getRecoverMutex() { return recoverMutex; }

  /**
   * @brief Retrieves the fd currently being used for outbound writes.
   */
  inline int getSocketFd() { return socketFd; }

  /**
   * @brief Marks the current socket dead to prevent additional writes.
   */
  inline void invalidateSocket() {
    lock_guard<std::mutex> guard(recoverMutex);
    socketFd = -1;
  }

  /**
   * @brief Returns the total number of packets written since construction.
   */
  inline int64_t getSequenceNumber() { return sequenceNumber; }

  /**
   * @brief Returns the accounted memory usage (bytes) of buffered packets.
   */
  inline int64_t getBackupSize() {
    lock_guard<std::mutex> guard(recoverMutex);
    return backupSize;
  }

 protected:
  /** @brief Synchronizes access to socket state and backup buffer. */
  mutex recoverMutex;
  /** @brief Platform socket helper. */
  shared_ptr<SocketHandler> socketHandler;
  /** @brief Encryption helper used before storing packets. */
  shared_ptr<CryptoHandler> cryptoHandler;
  /** @brief Current socket file descriptor for writes. */
  int socketFd;

  /** @brief Buffer of encrypted packets that may need to be replayed. */
  std::deque<Packet> backupBuffer;
  /** @brief Running size of the backup buffer. */
  int64_t backupSize;
  /** @brief Bytes buffered since the socket was lost; reset on revive. */
  int64_t disconnectedBytes;
  /** @brief Packets buffered since the socket was lost; reset on revive. */
  int64_t disconnectedPackets;
  /** @brief Sequence number that increments each time a packet is backed up. */
  int64_t sequenceNumber;

  /** @brief Frames and sends an encrypted packet on socketFd. Hold the
   * recover mutex. */
  BackedWriterWriteState sendPacket(const Packet& packet);
};
}  // namespace et

#endif  // __ET_BACKED_WRITER__
