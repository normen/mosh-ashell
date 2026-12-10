/*
 * Terminal::Display construction without terminfo.
 *
 * Upstream reads the capabilities it needs (ech, bce, smcup, rmcup) from the
 * terminfo database through ncurses. A WebAssembly command in a-Shell has no
 * terminfo and no ncurses, and a-Shell's terminal (SwiftTerm) implements the
 * xterm capabilities mosh relies on, so they are spelled out here.
 *
 * This file replaces mosh's src/terminal/terminaldisplayinit.cc; the rest of
 * the display code (terminaldisplay.cc) is compiled unchanged.
 */

#include "src/include/config.h"

#include "src/terminal/terminaldisplay.h"

#include <cstdlib>
#include <cstring>

using namespace Terminal;

Display::Display( bool use_environment )
  : has_ech( true ), has_bce( true ), has_title( true ), smcup( NULL ), rmcup( NULL )
{
  if ( !use_environment ) {
    /* Terminal::Complete uses a bare display to render state diffs. */
    return;
  }

  /* Check if we can set the window title and icon name. terminfo does not
     have reliable information on this, so upstream hardcodes a whitelist of
     terminal type prefixes; keep that behaviour. */
  static const char* const title_term_types[]
    = { "xterm", "rxvt", "kterm", "Eterm", "alacritty", "screen", "tmux" };

  has_title = false;
  const char* term_type = getenv( "TERM" );
  if ( term_type ) {
    for ( size_t i = 0; i < sizeof( title_term_types ) / sizeof( const char* ); i++ ) {
      if ( 0 == strncmp( term_type, title_term_types[i], strlen( title_term_types[i] ) ) ) {
        has_title = true;
        break;
      }
    }
  }

  if ( !getenv( "MOSH_NO_TERM_INIT" ) ) {
    /* xterm alternate screen buffer. As a side effect this is what makes
       a-Shell deliver raw keystrokes on hosts without tty_raw. */
    smcup = "\033[?1049h";
    rmcup = "\033[?1049l";
  }
}
