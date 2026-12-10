/*
 * Framed channel between the mosh client and the UDP bridge.
 *
 * WebAssembly has no sockets, so a small native process (runtime/bridge/mosh-bridge.py)
 * owns the UDP socket and relays datagrams over two files:
 *
 *   down: bridge -> client   the client reads it from its own offset
 *   up:   client -> bridge   the client appends to it
 *
 * They are regular files, not FIFOs. A read from a regular file returns
 * whatever has been written so far and never blocks, which is what a-Shell's
 * host needs: it does not report a FIFO as readable to poll, and it does not
 * honour non-blocking mode on one either.
 *
 * Both are byte streams, so every message is framed:
 *
 *   +------+------------------+-----------------+
 *   | type | length (u32 BE)  | payload         |
 *   +------+------------------+-----------------+
 *
 * Client to bridge:
 *   'D' datagram to send over UDP
 *   'R' rebind the UDP socket (mosh's port hopping)
 *   'H' hello, sent once the channel is open
 *   'T' terminal output for the bridge to write to the terminal
 *   'Q' the client is exiting, payload is its exit status
 *   'A' the client is reading generation N of the down file
 *   'C' the client now writes generation N of the up file
 *
 * Bridge to client:
 *   'D' datagram received from UDP
 *   'E' the bridge is terminating, payload is a UTF-8 message
 *   'W' a non-fatal problem, payload is a UTF-8 message
 *   'S' the last datagram did not fit the path MTU, no payload
 *   'H' the bridge's greeting, payload is a UTF-8 message
 *   'A' the bridge is reading generation N of the up file
 *   'C' the bridge now writes generation N of the down file
 *
 * The client never writes to its own standard output. a-Shell hands a command
 * its streams as thread_stdin/thread_stdout instead of as descriptors 0 and 1,
 * and it redirects writes only, so the bridge cannot read the pipeline it is
 * part of from descriptor 0. Terminal output therefore travels as 'T' frames
 * and the bridge writes it to the terminal.
 *
 * Generations
 *
 * A file that is appended to for as long as a session runs grows without
 * bound, so each direction is a pair of files, <base>.0 and <base>.1, and only
 * one of them is in use at a time:
 *
 *   - the reader says which generation it is on ('A', an epoch number) as
 *     soon as it starts reading it;
 *   - once the writer has that acknowledgement and the file it is writing has
 *     grown past a threshold, it writes a 'C' frame as the last frame of that
 *     file and continues in the other generation;
 *   - the reader, on that frame, moves to the other generation and reads it
 *     from offset 0.
 *
 * Nothing is lost and nothing is repeated: the frames before 'C' are read from
 * the old file in order, and the frames after it from the new one. The
 * generation the reader has left is emptied before it is written to again,
 * which the bridge does for both directions — the client never truncates a
 * file, because a WebAssembly command has no portable way to.
 */

#ifndef MOSH_ASHELL_BRIDGE_H
#define MOSH_ASHELL_BRIDGE_H

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace bridge {

enum FrameType : uint8_t {
  kFrameDatagram = 'D',
  kFrameRebind = 'R',
  kFrameHello = 'H',
  kFrameTerminal = 'T',
  kFrameQuit = 'Q',
  kFrameError = 'E',
  kFrameWarning = 'W',
  kFrameOversize = 'S',
  kFrameAck = 'A',
  kFrameRotate = 'C',
};

/* How much a channel file may hold before its writer moves to the other
   generation. The pair of files then stays under twice this, plus whatever a
   single pass appends. */
const uint64_t kDefaultRotateBytes = 1024 * 1024;

/* The smallest threshold that is honoured; anything below would move the file
   on every pass. */
const uint64_t kMinRotateBytes = 1024;

struct Frame {
  uint8_t type = 0;
  std::string payload;
};

class Channel
{
public:
  Channel() = default;

  /* Opens the first generation of both channel files, <down_path>.0 and
     <up_path>.0. */
  bool open( const std::string& down_path, const std::string& up_path, uint64_t rotate_bytes = kDefaultRotateBytes );
  void close( void );

  bool is_open( void ) const { return down_fd_ >= 0 && up_fd_ >= 0; }
  int down_fd( void ) const { return down_fd_; }
  int up_fd( void ) const { return up_fd_; }

  /* Queues a frame. Returns false when the bridge is gone or the queue is
     full; error() then says why. */
  bool queue( uint8_t type, const std::string& payload );

  bool has_pending( void ) const { return out_offset_ < out_.size() || !urgent_.empty(); }
  size_t pending_bytes( void ) const { return ( out_.size() - out_offset_ ) + urgent_.size(); }

  /*
   * True when frames have been queued for longer than `timeout_ms` without the
   * queue moving: no byte has been written since it was last empty. Queuing
   * more frames does not count as progress, so a busy screen does not look
   * like a bridge that stopped reading.
   */
  bool stalled( uint64_t timeout_ms ) const;

  /* Writes as much of the queue as the file takes right now. */
  bool flush( void );

  /* Reads whatever is available and decodes frames. Datagram frames go to the
     datagram queue, everything else to the control queue. */
  bool fill( void );

  bool has_datagram( void ) const { return !datagrams_.empty(); }
  bool pop_datagram( std::string* out );

  bool has_control( void ) const { return !control_.empty(); }
  bool pop_control( Frame* out );

  /* True once for every 'S' frame the bridge sent since the last call. */
  bool take_oversize_warning( void );

  bool dead( void ) const { return dead_; }
  const std::string& error( void ) const { return error_; }

  /* Frames received and sent, for --verbose diagnostics. */
  uint64_t datagrams_in( void ) const { return datagrams_in_; }
  uint64_t datagrams_out( void ) const { return datagrams_out_; }
  uint64_t rotations( void ) const { return rotations_; }

private:
  void fail( const std::string& why );
  std::string generation_path( const std::string& base, uint64_t epoch ) const;
  bool rotate_down( uint64_t epoch );
  bool rotate_up( void );
  void note_ack( const std::string& payload );

  int down_fd_ = -1;
  int up_fd_ = -1;

  std::string down_base_;
  std::string up_base_;

  /* The generation each side is on. Epochs count moves, so a stale
     acknowledgement can never be mistaken for a current one. */
  uint64_t down_epoch_ = 0;
  uint64_t up_epoch_ = 0;
  bool up_acked_ = false;
  uint64_t up_written_ = 0;
  bool quit_queued_ = false;
  uint64_t rotate_bytes_ = kDefaultRotateBytes;

  std::string in_;
  size_t in_offset_ = 0;

  std::string out_;
  size_t out_offset_ = 0;

  /* Frames that go out even while the file is being held back: the
     acknowledgements the bridge needs to move its own file. Without them two
     held queues would wait for each other. */
  std::string urgent_;

  /* Read scratch space. A WebAssembly stack is small, so this is on the heap. */
  std::vector<char> scratch_;

  std::deque<std::string> datagrams_;
  std::deque<Frame> control_;

  bool dead_ = false;
  std::string error_;
  bool oversize_ = false;
  uint64_t last_progress_ms_ = 0;

  uint64_t datagrams_in_ = 0;
  uint64_t datagrams_out_ = 0;
  uint64_t rotations_ = 0;
};

/* The process-wide channel the network layer sends through. */
Channel& channel( void );

} /* namespace bridge */

#endif /* MOSH_ASHELL_BRIDGE_H */
