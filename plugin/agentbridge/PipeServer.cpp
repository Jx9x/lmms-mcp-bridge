/*
 * PipeServer.cpp - platform-independent part of PipeServer: main-thread
 *                  dispatch and the per-client request loop. Each request
 *                  line is marshalled to the LMMS main thread via a
 *                  DispatchEvent + QSemaphore handshake. The transport
 *                  (run, readChunk, writeLine) is in PipeServer_win.cpp or
 *                  PipeServer_unix.cpp.
 *
 * No LMMS headers in this TU.
 */

#include "PipeServer.h"
#include "BridgeCommands.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>


namespace
{
	const int kMaxLine = 64 * 1024;
	const int kDispatchTimeoutMs = 30000;
}


QEvent::Type MainThreadDispatcher::s_type = QEvent::None;


MainThreadDispatcher::MainThreadDispatcher()
{
	// register the event type eagerly: this ctor runs on the main
	// thread before the pipe thread starts, so the lazy init in
	// eventType() never races between the two threads
	eventType();
}


MainThreadDispatcher::~MainThreadDispatcher()
{
}


QEvent::Type MainThreadDispatcher::eventType()
{
	if( s_type == QEvent::None )
	{
		s_type = (QEvent::Type) QEvent::registerEventType();
	}
	return s_type;
}


void MainThreadDispatcher::post( const std::function<void()> & _fn )
{
	QCoreApplication::postEvent( this,
						new DispatchEvent( eventType(), _fn ) );
}


void MainThreadDispatcher::customEvent( QEvent * _e )
{
	if( _e->type() == eventType() )
	{
		static_cast<DispatchEvent *>( _e )->run();
	}
}




void PipeServer::log( const QString & _msg )
{
	if( m_logFn )
	{
		m_logFn( _msg );
	}
}


void PipeServer::status( const QString & _msg )
{
	if( m_statusFn )
	{
		m_statusFn( _msg );
	}
}


// Post the request to the main thread and wait up to 30 s for the
// response. On timeout the pending Request is kept alive by the posted
// lambda's QSharedPointer capture and its late result is discarded.
bool PipeServer::dispatchLine( const QByteArray & _line,
								QByteArray & _response )
{
	QSharedPointer<Request> req( new Request );
	req->line = _line;
	BridgeCommands * commands = m_commands;
	m_dispatcher->post( [req, commands]()
	{
		req->response = commands->handle( req->line );
		req->done.release();
	} );

	const int tries = kDispatchTimeoutMs / 50;
	for( int i = 0; i < tries && !m_stopRequested; ++i )
	{
		if( req->done.tryAcquire( 1, 50 ) )
		{
			_response = req->response;
			return true;
		}
	}

	QJsonObject err;
	err["ok"] = false;
	err["cmd"] = QString::fromUtf8( _line.left( 200 ) );
	err["error"] = QString( "timeout waiting for LMMS main thread; command outcome may be indeterminate, so inspect the project before retrying an edit" );
	_response = QJsonDocument( err ).toJson( QJsonDocument::Compact );
	return false;
}


// Serves one connected client until it disconnects, breaks the transport or
// requestStop() is signalled (_stop). Newline-delimited requests; a line
// over 64 KiB gets an error reply and the client is dropped.
void PipeServer::serveClient( bool & _stop )
{
	QByteArray pending;
	_stop = false;
	bool dead = false;

	while( !dead && !_stop )
	{
		QByteArray chunk;
		if( !readChunk( chunk, _stop ) )
		{
			break;
		}
		pending.append( chunk );

		for(;;)
		{
			int nl = pending.indexOf( '\n' );
			if( nl < 0 )
			{
				break;
			}
			QByteArray line = pending.left( nl );
			pending.remove( 0, nl + 1 );
			if( line.endsWith( '\r' ) )
			{
				line.chop( 1 );
			}
			if( line.isEmpty() )
			{
				continue;
			}

			QByteArray resp;
			dispatchLine( line, resp );
			resp.append( '\n' );
			if( !writeLine( resp, _stop ) )
			{
				dead = true;
				break;
			}
		}

		if( !dead && pending.size() > kMaxLine )
		{
			QJsonObject err;
			err["ok"] = false;
			err["cmd"] = QString();
			err["error"] = QString( "line too long" );
			QByteArray resp = QJsonDocument( err ).toJson(
										QJsonDocument::Compact );
			resp.append( '\n' );
			writeLine( resp, _stop );
			log( "client sent overlong line, disconnecting" );
			break;
		}
	}
}
