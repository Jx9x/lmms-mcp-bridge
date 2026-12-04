/*
 * PipeServerUnixTests.cpp - behaviour of the Linux socket transport
 * (PipeServer_unix.cpp + the shared loop in PipeServer.cpp) without LMMS:
 * BridgeCommands::handle is replaced by an echo, the main thread pumps the
 * Qt event loop like LMMS does, and clients are plain AF_UNIX sockets.
 *
 * Build and run: make -f Makefile.linux test
 */

#include "PipeServer.h"
#include "BridgeCommands.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QElapsedTimer>
#include <QtCore/QTemporaryDir>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>


// the real handler needs LMMS; the transport only needs a reply per line
QByteArray BridgeCommands::handle( const QByteArray & _line )
{
	return "{\"echo\":\"" + _line + "\"}";
}


namespace
{
	int g_checks = 0, g_failures = 0;

	void check( bool _passed, const char * _name )
	{
		++g_checks;
		if( !_passed )
		{
			++g_failures;
			std::fprintf( stderr, "FAIL: %s\n", _name );
		}
	}

	// pump the main-thread event loop (as LMMS does) until _done or 5 s
	bool pumpUntil( const std::function<bool()> & _done )
	{
		QElapsedTimer t;
		t.start();
		while( !_done() && t.elapsed() < 5000 )
		{
			QCoreApplication::processEvents( QEventLoop::AllEvents, 20 );
		}
		return _done();
	}

	int connectTo( const QString & _path )
	{
		int fd = socket( AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0 );
		struct sockaddr_un a;
		memset( &a, 0, sizeof( a ) );
		a.sun_family = AF_UNIX;
		strncpy( a.sun_path, _path.toLocal8Bit().constData(), sizeof( a.sun_path ) - 1 );
		if( ::connect( fd, (struct sockaddr *) &a, sizeof( a ) ) != 0 )
		{
			close( fd );
			return -1;
		}
		return fd;
	}

	// send _request and read until '\n' or EOF, while the main thread pumps
	QByteArray exchange( int _fd, const QByteArray & _request )
	{
		std::atomic<bool> finished( false );
		QByteArray reply;
		std::thread client( [&]()
		{
			send( _fd, _request.constData(), _request.size(), MSG_NOSIGNAL );
			char c;
			while( recv( _fd, &c, 1, 0 ) == 1 )
			{
				reply.append( c );
				if( c == '\n' )
				{
					break;
				}
			}
			finished = true;
		} );
		pumpUntil( [&]() { return finished.load(); } );
		client.join();
		return reply;
	}

	// handle() above never touches members; any non-null object will do
	alignas( 8 ) char g_commands[sizeof( BridgeCommands )];

	struct Server
	{
		MainThreadDispatcher dispatcher;
		QString status;
		PipeServer * server;

		Server( const QString & _path ) :
			server( new PipeServer( _path, &dispatcher,
					reinterpret_cast<BridgeCommands *>( g_commands ),
					[]( const QString & ) {},
					[this]( const QString & s ) { status = s; } ) )
		{
			server->start();
			pumpUntil( [this]() { return !status.isEmpty(); } );
		}
		~Server()
		{
			delete server;		// requestStop + wait
		}
	};
}


int main( int argc, char ** argv )
{
	QCoreApplication application( argc, argv );
	QTemporaryDir dir;
	const QString path = dir.path() + "/bridge";
	const QByteArray cpath = path.toLocal8Bit();

	{
		Server s( path );
		check( s.status == "listening", "server listens on the socket path" );
		struct stat st;
		check( stat( cpath.constData(), &st ) == 0 && ( st.st_mode & 0777 ) == 0600,
				"socket is private to its owner (0600)" );

		int fd = connectTo( path );
		check( fd >= 0, "client connects" );
		check( exchange( fd, "ping\n" ) == "{\"echo\":\"ping\"}\n",
				"request line gets its reply from the main thread" );
		check( exchange( fd, "a\r\n" ) == "{\"echo\":\"a\"}\n",
				"CRLF line ending is accepted" );

		{
			Server second( path );
			check( second.status == "error: socket in use",
					"second instance refuses a socket another LMMS listens on" );
		}
		check( exchange( fd, "still\n" ) == "{\"echo\":\"still\"}\n",
				"refused second instance leaves the first one serving" );

		const QByteArray overlong = QByteArray( 70 * 1024, 'x' );
		QByteArray reply = exchange( fd, overlong );
		check( reply.contains( "line too long" ), "line over 64 KiB is rejected" );
		char c;
		check( recv( fd, &c, 1, 0 ) == 0, "client with overlong line is disconnected" );
		close( fd );

		fd = connectTo( path );
		check( exchange( fd, "next\n" ) == "{\"echo\":\"next\"}\n",
				"next client is served after a disconnect" );

		// stop while the client is idle-connected: poll must wake up
		std::atomic<bool> gone( false );
		std::thread stopper( [&]() { s.server->requestStop(); s.server->wait( 5000 ); gone = true; } );
		pumpUntil( [&]() { return gone.load(); } );
		stopper.join();
		check( gone && s.status == "stopped", "stop request ends the server with a client connected" );
		check( access( cpath.constData(), F_OK ) != 0, "stopped server removes its socket file" );
		close( fd );
	}

	{
		// leftover of a crashed LMMS: a socket file nobody listens on
		int stale = socket( AF_UNIX, SOCK_STREAM, 0 );
		struct sockaddr_un a;
		memset( &a, 0, sizeof( a ) );
		a.sun_family = AF_UNIX;
		strncpy( a.sun_path, cpath.constData(), sizeof( a.sun_path ) - 1 );
		bind( stale, (struct sockaddr *) &a, sizeof( a ) );
		close( stale );

		Server s( path );
		check( s.status == "listening", "stale socket file of a crashed LMMS is replaced" );
	}

	{
		unlink( cpath.constData() );
		FILE * f = fopen( cpath.constData(), "w" );
		if( f )
		{
			fclose( f );
		}
		Server s( path );
		check( s.status == "error: bind failed", "regular file at the socket path is never deleted" );
		check( access( cpath.constData(), F_OK ) == 0, "regular file at the socket path survives" );
		unlink( cpath.constData() );
	}

	{
		Server s( dir.path() + "/" + QString( 120, 'x' ) );
		check( s.status == "error: bad socket path", "path longer than sun_path is reported" );
	}

	std::printf( "%d checks, %d failures\n", g_checks, g_failures );
	return g_failures == 0 ? 0 : 1;
}
