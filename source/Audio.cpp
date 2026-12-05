#include "Audio.h"

#include "Diag.h"

#include <earshot/testing.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <cstring>
#include <mutex>

namespace eido
{
namespace
{
BackendFactory g_factory = nullptr;

/// The capture devices, listed once per process and again on each Rescan.
/// Listing talks to the OS (CoreAudio: 146 ms for the process's first list on
/// an M4 Max, 25-40 ms after), so it is done where nothing is racing it: the
/// first InitGL in the process (EnsureListed), Rescan, never a constructor.
/// Arena 7.29 deinitialises a plugin on another thread while it instantiates
/// the next, and the SDK's instantiateGL reads its prototype again after the
/// constructor returns, so a slow constructor is overtaken (EXC_BAD_ACCESS at
/// 0x8 in instantiateGL, 2026-12-05, from the first instance's 146 ms list);
/// InitGL runs after that last read.
///
/// And never on a thread of its own: Arena's scan constructs the prototype
/// (FF_INITIALISE), deinitialises it and dlcloses the bundle at once, on its
/// main thread. dlclose runs the bundle's static destructors under dyld's
/// loader lock; a listing thread inside CoreAudio (AudioComponentFindNext ->
/// os_log_create -> _dyld_register_func_for_add_image) waits for that lock,
/// and a static that joins the thread waits for it: Arena hung at startup
/// (2026-12-05, `edtest --scan` reproduces it). A thread left running instead
/// would run code from an unloaded image. So: no threads here at all.
///
/// Instances made before the list exist with the host FFT and System default
/// only; each takes the list in at its next frame or parameter
/// (g_devicesGeneration says a newer one exists).
std::mutex g_devicesLock;
bool g_devicesListed = false;
std::vector< earshot::DeviceInfo > g_devices;
std::atomic< uint32_t > g_devicesGeneration { 0 };///< bumped by every list published; 0 = none yet

constexpr const char* kHostLabel    = "Resolume FFT (no pitch)";
constexpr const char* kDefaultLabel = "System default";
constexpr const char* kEmptySlot    = "(none)";

/// EIDOPHONE_NO_DEVICES=1: never ask the OS for its devices (verify.sh sets it
/// for oxbow, so no step of verification talks to CoreAudio at all; woofer's).
bool devicesDisabled()
{
	const char* v = std::getenv( "EIDOPHONE_NO_DEVICES" );
	return v != nullptr && *v != '\0' && std::strcmp( v, "0" ) != 0;
}

/// The OS's list now (or the harness's backend's, or none). Blocks: never
/// from a constructor.
std::vector< earshot::DeviceInfo > listNow()
{
	if( g_factory != nullptr )
	{
		//A throwaway backend of the harness's kind: it lists, it opens nothing.
		if( auto lister = g_factory() )
			return lister->enumerate();
		return {};
	}
	if( devicesDisabled() )
		return {};
	return earshot::listDevices();
}

/// Make `devices` the process's list.
void publish( std::vector< earshot::DeviceInfo > devices )
{
	std::lock_guard< std::mutex > guard( g_devicesLock );
	g_devices       = std::move( devices );
	g_devicesListed = true;
	g_devicesGeneration.fetch_add( 1, std::memory_order_release );
}

earshot::Config makeConfig()
{
	earshot::Config c;
	c.maxChannels = 2;
	return c;
}

/// A frequency for the log, to 0.1 Hz.
std::string fmtHz( double hz )
{
	char text[ 32 ];
	std::snprintf( text, sizeof( text ), "%.1f", hz );
	return text;
}
} // namespace

double BinHz( int j, BinLaw law, double sampleRate, int bins )
{
	//earshot's HostAnalyser::binHz, the same two laws: bin j's centre.
	const double nyquist = 0.5 * sampleRate;
	const double u       = ( j + 0.5 ) / std::max( 1, bins );
	if( law == BinLaw::Log )
		return 20.0 * std::pow( nyquist / 20.0, u );
	return u * nyquist;
}

Drive DriveFrom( const earshot::Frame& frame, const float* bins, int binCount, BinLaw law, double hostRate, double previousOmega, int hooks )
{
	Drive d;
	d.omega = previousOmega;
	if( frame.source == earshot::Source::Device )
	{
		d.fromDevice = true;
		//The loudness: the band envelopes' RMS, voiced or not.
		double e2 = 0.0;
		for( int b = 0; b < frame.bandCount; ++b )
			e2 += static_cast< double >( frame.bands[ b ].envelope ) * frame.bands[ b ].envelope;
		d.loudness = std::sqrt( e2 );
		if( frame.pitch.valid && frame.pitch.voiced && frame.pitch.hz > 0.0f )
		{
			d.note  = true;
			d.hz    = frame.pitch.hz;
			d.omega = ( hooks & kHookHzAsOmega ) ? d.hz : 2.0 * kPi * d.hz;
		}
		else if( previousOmega <= 0.0 )
		{
			//No pitch yet: the strongest partial in the pitch range (loudest first).
			for( int i = 0; i < frame.partialCount; ++i )
			{
				const double hz = frame.partials[ i ].hz;
				if( hz >= earshot::Config().pitchMinHz && hz <= earshot::Config().pitchMaxHz )
				{
					d.seeded = true;
					d.hz     = hz;
					d.omega  = 2.0 * kPi * hz;
					break;
				}
			}
		}
		else
			d.hz = previousOmega / ( 2.0 * kPi );
		return d;
	}
	if( frame.source != earshot::Source::Host || bins == nullptr || binCount < 2 )
		return d;
	//The fallback: no pitch exists. The strongest bin (bin 0 left out: it is
	//DC and everything below its upper edge) is the guess.
	int best         = -1;
	double bestValue = 0.0;
	for( int j = ( hooks & kHookBinZero ) ? 0 : 1; j < binCount; ++j )
	{
		const double value = bins[ j ];
		if( std::isfinite( value ) && value > bestValue )
		{
			bestValue = value;
			best      = j;
		}
	}
	if( best < 0 )
		return d;
	d.note     = true;
	d.bin      = best;
	//On the host's axis: bin j spans [j, j+1) x rate / 128 under Linear
	//(375 Hz at Arena's 48 kHz engine, measured), so its centre is the note.
	d.hz       = BinHz( best, law, ( hooks & kHookAssumed441 ) ? 44100.0 : hostRate, binCount );
	d.omega    = 2.0 * kPi * d.hz;
	d.loudness = bestValue;
	return d;
}

double ReleasePeak( double peak, double loudness, double dt, int hooks )
{
	const double released = ( hooks & kHookPeakHeld ) ? peak : peak * std::exp( -std::max( dt, 0.0 ) / kPeakRelease );
	return std::max( { loudness, released, kPeakFloor } );
}

void AudioInput::SetBackendFactoryForTest( BackendFactory factory )
{
	std::lock_guard< std::mutex > guard( g_devicesLock );
	g_factory       = factory;
	g_devicesListed = false;
	g_devices.clear();
}

void AudioInput::EnsureListed()
{
	{
		std::lock_guard< std::mutex > guard( g_devicesLock );
		if( g_devicesListed )
			return;
	}
	publish( listNow() );//outside the lock: a constructor's CachedDevices never waits on the OS
}

bool AudioInput::CachedDevices( std::vector< earshot::DeviceInfo >& devices, uint32_t& generation )
{
	std::lock_guard< std::mutex > guard( g_devicesLock );
	generation = g_devicesGeneration.load( std::memory_order_acquire );
	if( !g_devicesListed )
		return false;
	devices = g_devices;
	return true;
}

const char* AudioInput::HostLabel()
{
	return kHostLabel;
}

AudioInput::AudioInput()
{
	wanted = makeConfig();
	//earshot's Engine (0.3 ms of allocation) is made at its first use, not
	//here: see eng().
	//The process's list if there is one yet (see g_devices); nothing here
	//lists, blocks, writes or logs.
	fill( false );
}

AudioInput::~AudioInput() = default;

earshot::Engine& AudioInput::eng() const
{
	if( !engine )
	{
		if( g_factory != nullptr )
			engine = std::make_unique< earshot::Engine >( wanted, g_factory() );
		else
			engine = std::make_unique< earshot::Engine >( wanted );
		if( !engine->ok() )
			diag::error( "earshot could not allocate: the plate will not be driven" );
	}
	return *engine;
}

void AudioInput::Refresh( bool fresh )
{
	if( fresh )
		publish( listNow() );
	else
		EnsureListed();
	fill( true );
}

bool AudioInput::Poll()
{
	if( g_devicesGeneration.load( std::memory_order_acquire ) == menuGeneration )
		return false;
	fill( true );
	return true;
}

void AudioInput::fill( bool log )
{
	std::vector< earshot::DeviceInfo > devices;
	menuListed = CachedDevices( devices, menuGeneration );
	slots.clear();
	slots.push_back( { kHostLabel, "", 0.0f } );
	slots.push_back( { kDefaultLabel, earshot::kDefaultDevice, earshot::deviceKey( earshot::kDefaultDevice ) } );
	int listed = 0;
	for( const earshot::DeviceInfo& d : devices )
	{
		if( static_cast< int >( slots.size() ) >= kDeviceElements )
			break;
		const float key = ( hooks & kHookMenuByIndex ) ? static_cast< float >( slots.size() ) : earshot::deviceKey( d.name.c_str() );
		seen[ key ]     = d.name;
		slots.push_back( { d.name.substr( 0, 40 ), d.name, key } );
		++listed;
	}
	//Spares: distinct values no key can take (keys are 0 .. 2^23 - 1), never "".
	for( int spare = 1; static_cast< int >( slots.size() ) < kDeviceElements; ++spare )
		slots.push_back( { kEmptySlot, "", -static_cast< float >( spare ) } );
	if( log && menuListed )
		diag::info( "audio devices: " + std::to_string( listed ) + " listed" );

	//A device remembered by key and now present again: open it by name. One
	//chosen before the process's first list came: open it now, or, if the
	//list has no such device, say Missing as Select would have.
	if( applied > 0.0f )
	{
		const auto known = seen.find( applied );
		if( known != seen.end() && known->second != requested )
		{
			requested = known->second;
			feeding   = false;
			eng().selectDevice( requested.c_str() );
			if( log )
				diag::info( "audio device after rescan: " + requested );
		}
		else if( known == seen.end() && pendingKey && menuListed )
		{
			requested = missingName( applied );
			feeding   = false;
			eng().selectDevice( requested.c_str() );
			if( log )
				diag::info( "audio device: " + requested );
		}
	}
	if( menuListed )
		pendingKey = false;
}

std::string AudioInput::missingName( float value )
{
	return "(missing device " + std::to_string( static_cast< long >( value ) ) + ")";
}

void AudioInput::Select( float value )
{
	if( value == applied || !std::isfinite( value ) )
		return;
	applied    = value;
	feeding    = false;//any select ends a feed
	pendingKey = false;
	std::string name;
	if( value <= 0.0f )
		name.clear();//the host FFT, or a spare
	else if( value == earshot::deviceKey( earshot::kDefaultDevice ) )
		name = earshot::kDefaultDevice;
	else
	{
		const auto known = seen.find( value );
		//A key with no device met in this process: ask for a name that cannot
		//match, so earshot says Missing (never the default). Rescan resolves it
		//once the device is back. Before the process's first list (a
		//composition's value, set as the instance is made) it is not known
		//to be missing: the host FFT until the list comes, then fill() opens
		//it or says Missing.
		if( known != seen.end() )
			name = known->second;
		else if( menuListed )
			name = missingName( value );
		else
			pendingKey = true;
	}
	requested = name;
	eng().selectDevice( name.c_str() );
	if( pendingKey )
		diag::info( "audio device: key " + std::to_string( static_cast< long >( value ) ) + ", the host FFT until the device list is in" );
	else
		diag::info( "audio device: " + ( name.empty() ? std::string( kHostLabel ) : name ) );
}

const earshot::Frame& AudioInput::Frame() const
{
	return eng().frame();
}

earshot::CaptureState AudioInput::State() const
{
	return eng().captureState();
}

void AudioInput::Feed( const float* interleaved, int frames, int rate, int channels )
{
	if( !feeding )
	{
		eng().feedBegin( rate, channels );
		feeding = true;
	}
	eng().feed( interleaved, frames );
}

void AudioInput::SetHostRate( unsigned int rate )
{
	if( rate < 8000 || rate > 768000 || rate == hostRate )
		return;
	hostRate                    = rate;
	wanted.hostBins.sampleRate  = static_cast< double >( rate );
	eng().configure( wanted );
	diag::info( "host audio at " + std::to_string( rate ) + " Hz: Resolume's FFT bins are " + fmtHz( rate / 128.0 ) + " Hz each" );
}

double AudioInput::HostRate() const
{
	return eng().config().hostBins.sampleRate;
}

Drive AudioInput::Update( double hostSeconds, const float* bins, int binCount, double clarity, BinLaw law )
{
	//One Config for every change: earshot applies a configure() at the next
	//update(), and a second one before that replaces the first, so Clarity
	//built on eng().config() would undo a host rate set this frame.
	if( clarity != appliedClarity )
	{
		wanted.pitchClarity = static_cast< float >( clarity );
		eng().configure( wanted );
		appliedClarity = clarity;
	}
	const earshot::Frame& f = eng().update( hostSeconds, bins, binCount );
	if( f.capture != lastState )
	{
		earshot::Status status;
		eng().status( status );
		std::string line = std::string( "capture " ) + earshot::toString( lastState ) + " -> " + earshot::toString( f.capture );
		if( status.requested[ 0 ] )
			line += std::string( " requested=\"" ) + status.requested + "\"";
		if( status.opened[ 0 ] )
			line += std::string( " opened=\"" ) + status.opened + "\"";
		if( status.error[ 0 ] )
			line += std::string( " error=\"" ) + status.error + "\"";
		if( f.capture == earshot::CaptureState::Silent || f.capture == earshot::CaptureState::Missing || f.capture == earshot::CaptureState::Failed )
			diag::warn( line );
		else
			diag::info( line );
		lastState = f.capture;
	}
	//A new stream (another device, a restart) starts without a pitch.
	if( f.generation != generation )
	{
		generation = f.generation;
		lastOmega  = 0.0;
	}
	const double rate = eng().config().hostBins.sampleRate;
	Drive d           = DriveFrom( f, bins, binCount, law, rate, lastOmega, hooks );
	lastOmega         = d.omega;
	//The fallback's note, logged once it has held a second (a tone, a held
	//chord): what frequency Resolume's FFT is driving the plate at. Once per
	//held note: again only for another bin, or after silence (Arena's bins
	//are exactly 0 then, and no bin is taken).
	if( d.bin < 0 )
		loggedBin = -1;
	if( d.bin != heldBin )
	{
		heldBin   = d.bin;
		heldSince = hostSeconds;
	}
	else if( heldBin >= 0 && heldBin != loggedBin && hostSeconds - heldSince >= 1.0 )
	{
		loggedBin = heldBin;
		diag::info( "Resolume FFT note held 1 s: bin " + std::to_string( heldBin ) + ", " + fmtHz( d.hz ) + " Hz (" + std::string( law == BinLaw::Log ? "Log" : "Linear" )
		            + ", bins on a " + std::to_string( static_cast< long >( rate ) ) + " Hz axis)" );
	}
	const double dt = lastSeconds >= 0.0 ? hostSeconds - lastSeconds : 0.0;
	lastSeconds     = hostSeconds;
	peak            = ReleasePeak( peak, d.loudness, dt, hooks );
	d.relative      = d.loudness >= kGate ? d.loudness / peak : 0.0;
	return d;
}

} // namespace eido
