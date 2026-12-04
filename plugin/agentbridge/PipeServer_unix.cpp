/*
 * PipeServer_unix.cpp - Linux/Unix transport of PipeServer: a Unix domain
 *                       stream socket on a dedicated QThread, mirroring the
 *                       Windows named pipe in PipeServer_win.cpp (one client
 *                       at a time, local same-user clients only, stoppable
 *                       from the main thread). The request loop and the
 *                       main-thread dispatch are shared in PipeServer.cpp.
 *
 * Why plain POSIX sockets and not QLocalServer: QLocalServer lives in
 * Qt5Network, which the Windows build does not link, and it needs an event
 * loop in this thread. poll() on {socket, self-pipe} gives the same
 * "wait for I/O or stop" shape as WaitForMultipleObjects on Windows.
 *
 * No LMMS headers in this TU.
 */

#include "PipeServer.h"

#include <cerrno>
#include <cstring>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>


namespace
{
	const int kBufferSize = 8192;

	QString sysError( int _err, const QString & _what )
	{
		return QString( "%1 failed: %2 (errno %3)" )
			.arg( _what, QString::fromLocal8Bit( strerror( _err ) ) )
			.arg( _err );
	}

	// Waits until _fd is ready for _events or the stop pipe is written.
	// Returns 1 (ready), 0 (stop requested) or -1 (poll error, errno set).
	int waitReady( int _fd, short _events, int _wakeFd )
	{
		struct pollfd fds[2];
		fds[0].fd = _wakeFd;
		fds[0].events = POLLIN;
		fds[1].fd = _fd;
		fds[1].events = _events;
		for(;;)
		{
			fds[0].revents = 0;
			fds[1].revents = 0;
			int r = poll( fds, 2, -1 );
			if( r < 0 && errno == EINTR )
			{
				continue;
			}
			if( r < 0 )
			{
				return -1;
			}
			if( fds[0].revents )
			{
				return 0;
			}
			// POLLHUP/POLLERR count as ready: the following recv/send
			// reports what happened
			return 1;
		}
	}

	bool fillAddress( const QString & _path, struct sockaddr_un & _addr )
	{
		const QByteArray path = _path.toLocal8Bit();
		memset( &_addr, 0, sizeof( _addr ) );
		_addr.sun_family = AF_UNIX;
		if( path.isEmpty() || path.size() >= (int) sizeof( _addr.sun_path ) )
		{
			return false;
		}
		memcpy( _addr.sun_path, path.constData(), path.size() );
		return true;
	}

	// True when something accepts connections on _addr, i.e. another LMMS
	// instance already owns the socket (the Windows build gets the same
	// guarantee from FILE_FLAG_FIRST_PIPE_INSTANCE).
	bool someoneListens( const struct sockaddr_un & _addr )
	{
		int probe = socket( AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0 );
		if( probe < 0 )
		{
			return false;
		}
		bool listening = ::connect( probe, (const struct sockaddr *) &_addr,
									sizeof( _addr ) ) == 0;
		close( probe );
		return listening;
	}
}




PipeServer::PipeServer( const QString & _pipeName,
						MainThreadDispatcher * _dispatcher,
						BridgeCommands * _commands,
						const std::function<void( const QString & )> & _logFn,
						const std::function<void( const QString & )> & _statusFn,
						QObject * _parent ) :
	QThread( _parent ),
	m_pipeName( _pipeName ),
	m_dispatcher( _dispatcher ),
	m_commands( _commands ),
	m_logFn( _logFn ),
	m_statusFn( _statusFn ),
	m_stopRequested( false ),
	m_listenFd( -1 ),
	m_clientFd( -1 )
{
	m_wakeFds[0] = -1;
	m_wakeFds[1] = -1;
	if( pipe2( m_wakeFds, O_CLOEXEC | O_NONBLOCK ) != 0 )
	{
		m_wakeFds[0] = -1;
		m_wakeFds[1] = -1;
	}
}


PipeServer::~PipeServer()
{
	if( isRunning() )
	{
		requestStop();
		wait( 5000 );
	}
	for( int i = 0; i < 2; ++i )
	{
		if( m_wakeFds[i] >= 0 )
		{
			close( m_wakeFds[i] );
			m_wakeFds[i] = -1;
		}
	}
}


void PipeServer::requestStop()
{
	m_stopRequested = true;
	if( m_wakeFds[1] >= 0 )
	{
		// never drained: once stopped, every later poll wakes at once
		const char byte = 's';
		ssize_t ignored = write( m_wakeFds[1], &byte, 1 );
		(void) ignored;
	}
}


bool PipeServer::readChunk( QByteArray & _chunk, bool & _stop )
{
	_stop = false;
	int w = waitReady( m_clientFd, POLLIN, m_wakeFds[0] );
	if( w == 0 )
	{
		_stop = true;
		return false;
	}
	if( w < 0 )
	{
		log( sysError( errno, "poll(read)" ) );
		return false;
	}

	char buf[kBufferSize];
	ssize_t n;
	do
	{
		n = recv( m_clientFd, buf, sizeof( buf ), 0 );
	} while( n < 0 && errno == EINTR );

	if( n < 0 )
	{
		if( errno != ECONNRESET )
		{
			log( sysError( errno, "recv" ) );
		}
		return false;
	}
	if( n == 0 )
	{
		return false;		// client closed its end
	}
	_chunk.append( buf, (int) n );
	return true;
}


bool PipeServer::writeLine( const QByteArray & _line, bool & _stop )
{
	_stop = false;
	const char * data = _line.constData();
	ssize_t left = _line.size();
	while( left > 0 )
	{
		int w = waitReady( m_clientFd, POLLOUT, m_wakeFds[0] );
		if( w == 0 )
		{
			_stop = true;
			return false;
		}
		if( w < 0 )
		{
			log( sysError( errno, "poll(write)" ) );
			return false;
		}
		// MSG_NOSIGNAL: a vanished client must not SIGPIPE all of LMMS
		ssize_t n = send( m_clientFd, data, left, MSG_NOSIGNAL );
		if( n < 0 && ( errno == EINTR || errno == EAGAIN ) )
		{
			continue;
		}
		if( n < 0 )
		{
			if( errno != EPIPE && errno != ECONNRESET )
			{
				log( sysError( errno, "send" ) );
			}
			return false;
		}
		data += n;
		left -= n;
	}
	return true;
}


void PipeServer::run()
{
	if( m_wakeFds[0] < 0 )
	{
		log( "cannot create stop pipe; pipe server not started" );
		status( "error: pipe2 failed" );
		return;
	}

	struct sockaddr_un addr;
	if( !fillAddress( m_pipeName, addr ) )
	{
		log( "socket path is empty or too long: " + m_pipeName );
		status( "error: bad socket path" );
		return;
	}

	m_listenFd = socket( AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0 );
	if( m_listenFd < 0 )
	{
		log( sysError( errno, "socket" ) );
		status( "error: socket failed" );
		return;
	}

	int rc = bind( m_listenFd, (struct sockaddr *) &addr, sizeof( addr ) );
	if( rc != 0 && errno == EADDRINUSE )
	{
		// A socket file left by a crashed LMMS refuses connections and may
		// be replaced; a live one belongs to another instance. Anything
		// that is not a socket is never deleted.
		struct stat st;
		if( someoneListens( addr ) )
		{
			log( "another LMMS bridge already listens on " + m_pipeName );
			status( "error: socket in use" );
			close( m_listenFd );
			m_listenFd = -1;
			return;
		}
		if( lstat( addr.sun_path, &st ) == 0 && S_ISSOCK( st.st_mode ) )
		{
			unlink( addr.sun_path );
			rc = bind( m_listenFd, (struct sockaddr *) &addr,
														sizeof( addr ) );
		}
		else
		{
			errno = EADDRINUSE;
		}
	}
	if( rc != 0 )
	{
		log( sysError( errno, "bind(" + m_pipeName + ")" ) );
		status( "error: bind failed" );
		close( m_listenFd );
		m_listenFd = -1;
		return;
	}

	// only this user may connect: the fallback directory /tmp is shared
	chmod( addr.sun_path, 0600 );
	struct stat own;
	const bool haveOwn = lstat( addr.sun_path, &own ) == 0;

	if( listen( m_listenFd, 1 ) != 0 )
	{
		log( sysError( errno, "listen" ) );
		status( "error: listen failed" );
		close( m_listenFd );
		m_listenFd = -1;
		unlink( addr.sun_path );
		return;
	}

	log( "pipe server listening on " + m_pipeName );
	status( "listening" );

	while( !m_stopRequested )
	{
		int w = waitReady( m_listenFd, POLLIN, m_wakeFds[0] );
		if( w == 0 )
		{
			break;
		}
		if( w < 0 )
		{
			log( sysError( errno, "poll(accept)" ) );
			break;
		}

		m_clientFd = accept4( m_listenFd, NULL, NULL, SOCK_CLOEXEC );
		if( m_clientFd < 0 )
		{
			if( errno == EINTR || errno == ECONNABORTED || errno == EAGAIN )
			{
				continue;
			}
			log( sysError( errno, "accept4" ) );
			break;
		}

		// counterpart of PIPE_REJECT_REMOTE_CLIENTS: same user only
		struct ucred cred;
		socklen_t credLen = sizeof( cred );
		if( getsockopt( m_clientFd, SOL_SOCKET, SO_PEERCRED, &cred,
														&credLen ) != 0 ||
			cred.uid != geteuid() )
		{
			log( "rejected client of another user" );
			close( m_clientFd );
			m_clientFd = -1;
			continue;
		}

		log( "client connected" );
		status( "client connected" );

		bool stop = false;
		serveClient( stop );

		close( m_clientFd );
		m_clientFd = -1;
		log( "client disconnected" );
		status( "listening" );

		if( stop )
		{
			break;
		}
	}

	close( m_listenFd );
	m_listenFd = -1;

	// remove the socket file only if it is still ours
	struct stat now;
	if( haveOwn && lstat( addr.sun_path, &now ) == 0 &&
		now.st_dev == own.st_dev && now.st_ino == own.st_ino )
	{
		unlink( addr.sun_path );
	}
	log( "pipe server stopped" );
	status( "stopped" );
}
