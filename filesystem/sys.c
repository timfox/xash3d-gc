/*
sys.c - stringlist, directory walk, raw OS file I/O for filesystem
Copyright (C) 2003-2006 Mathieu Olivier
Copyright (C) 2000-2007 DarkPlaces contributors
Copyright (C) 2007 Uncle Mike
Copyright (C) 2015-2023 Xash3D FWGS contributors

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/

#define _GNU_SOURCE 1

#include "build.h"
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <time.h>
#include <errno.h>

#if XASH_WIN32
	#include <direct.h>
	#include <io.h>
	#include "utflib.h"
#elif XASH_DOS4GW
	#include <direct.h>
#else
	#include <dirent.h>
#endif

#if HAVE_MEMFD_CREATE
	#include <sys/mman.h>
#endif

#if XASH_GAMECUBE
#define STRINGLIST_GROW 64
#else
#define STRINGLIST_GROW 4096
#endif

#include <stdio.h>
#include <stdlib.h>
#include "port.h"
#include "crtlib.h"
#include "filesystem.h"
#include "filesystem_internal.h"
#include "common/com_strings.h"

#if XASH_GAMECUBE
extern int Sys_CheckParm( const char *parm );
/* G278: intro VO file_t slots when FileSystem pool + libc heap both refuse ~2 KiB.
 * Two slots: gmorn plays while time VO is prefetched. */
static file_t s_gc_intro_file[2];
static qboolean s_gc_intro_file_busy[2];
static file_t s_gc_bsp_file;
static qboolean s_gc_bsp_file_busy;
/* Kept for diagnostics; true while any intro static slot is busy. */
qboolean g_gc_intro_file_busy;

void GC_IntroFileRelease( file_t *f )
{
	int i;

	if( !f )
		return;
	for( i = 0; i < 2; i++ )
	{
		if( f == &s_gc_intro_file[i] )
		{
			s_gc_intro_file_busy[i] = false;
			break;
		}
	}
	g_gc_intro_file_busy = s_gc_intro_file_busy[0] || s_gc_intro_file_busy[1];
}

void GC_BspFileRelease( file_t *f )
{
	if( f == &s_gc_bsp_file )
	{
		s_gc_bsp_file_busy = false;
		memset( f, 0, sizeof( *f ));
	}
}

/* Smoke (-gcmap), New Game, menu play-start, and listen boots all reach
 * map load with the heap under a few kilobytes. */
static qboolean FS_GCLowMemBoot( void )
{
	return Sys_CheckParm( "-gcnewgame" )
		|| Sys_CheckParm( "-gcmap" )
		|| Sys_CheckParm( "-gcmenuplaystart" )
		|| Sys_CheckParm( "-gclistenserver" );
}

/* Set by the zip opener for the member FS_OpenHandle is about to open.
 * Cleared as soon as that call returns. */
static const char *fs_gc_opening_name;

void FS_GCNoteOpening( const char *name )
{
	fs_gc_opening_name = name;
}

/* Studio meshes the tram precaches are a few kilobytes (w_crowbar is 2472
 * bytes). The 64 KiB gate left them unread once the heap could not spare a
 * file_t. A BSP reload is not a .mdl, so it still has to be map-sized. */
static qboolean FS_GCOpeningIsStudio( void )
{
	return fs_gc_opening_name && Q_stristr( fs_gc_opening_name, ".mdl" );
}

/* Drop a file_t opened under the low-memory fallback. A borrowed fd is the
 * archive's own descriptor, so closing it would close the pk3. */
static void FS_GCDropOpened( file_t *file )
{
	if( !file )
		return;
	if( file->handle >= 0 && !FBitSet( file->flags, FILE_GC_BORROWED_FD ))
		close( file->handle );
	file->handle = -1;
	if( FBitSet( file->flags, FILE_GC_BSP_STATIC ))
	{
		GC_BspFileRelease( file );
		return;
	}
	if( FBitSet( file->flags, FILE_SYS_MALLOC ))
	{
		free( file );
		return;
	}
	Mem_Free( file );
}
#endif

#if !defined( O_BINARY )
	#define O_BINARY 0
#endif

#if !defined( O_TEXT )
	#define O_TEXT 0
#endif

#if !defined( MFD_NOEXEC_SEAL )
	#define MFD_NOEXEC_SEAL 8U
#endif

#if !defined( S_ISREG )
	#define S_ISREG( m ) ( FBitSet( m, S_IFMT ) == S_IFREG )
#endif

#if !defined( S_ISDIR )
	#define S_ISDIR( m ) ( FBitSet( m, S_IFMT ) == S_IFDIR )
#endif

#if !XASH_PSVITA && !XASH_NSWITCH
	#define HAVE_DUP
#endif

/*
=============================================================================

FILEMATCH COMMON SYSTEM

=============================================================================
*/
void stringlistinit( stringlist_t *list )
{
	memset( list, 0, sizeof( *list ));
}

void stringlistfreecontents( stringlist_t *list )
{
	for( int i = 0; i < list->numstrings; i++ )
	{
		if( list->strings[i] )
			Mem_Free( list->strings[i] );
		list->strings[i] = NULL;
	}

	if( list->strings )
		Mem_Free( list->strings );

	list->numstrings = 0;
	list->maxstrings = 0;
	list->strings = NULL;
}

void stringlistappend( stringlist_t *list, const char *text )
{
	size_t textlen;

	if( !Q_strcmp( text, "." ) || !Q_strcmp( text, ".." ))
		return; // ignore the virtual directories

	if( list->numstrings >= list->maxstrings )
	{
		list->maxstrings += STRINGLIST_GROW;
		list->strings = Mem_Realloc( fs_mempool, list->strings, list->maxstrings * sizeof( *list->strings ));
	}

	textlen = Q_strlen( text ) + 1;
	list->strings[list->numstrings] = Mem_Calloc( fs_mempool, textlen );
	memcpy( list->strings[list->numstrings], text, textlen );
	list->numstrings++;
}

void stringlistsort( stringlist_t *list )
{
	// this is a selection sort (finds the best entry for each slot)
	for( int i = 0; i < list->numstrings - 1; i++ )
	{
		for( int j = i + 1; j < list->numstrings; j++ )
		{
			if( Q_strcmp( list->strings[i], list->strings[j] ) > 0 )
			{
				char *temp = list->strings[i];
				list->strings[i] = list->strings[j];
				list->strings[j] = temp;
			}
		}
	}
}

// convert names to lowercase because dos doesn't care, but pattern matching code often does
MAYBE_UNUSED static void listlowercase( stringlist_t *list )
{
	for( int i = 0; i < list->numstrings; i++ )
	{
		for( char *c = list->strings[i]; *c; c++ )
			*c = Q_tolower( *c );
	}
}

void listdirectory( stringlist_t *list, const char *path, qboolean dirs_only )
{
#if XASH_WIN32
	char pattern[4096];
	Q_snprintf( pattern, sizeof( pattern ), "%s/*", path );

	// ask for the directory listing handle
	struct _finddata_t n_file = { 0 };
	intptr_t hFile = _findfirst( pattern, &n_file );
	if( hFile == -1 )
		return;

	// start a new chain with the the first name
	stringlistappend( list, n_file.name );

	// iterate through the directory
	while( _findnext( hFile, &n_file ) == 0 )
	{
		if( dirs_only && !FBitSet( n_file.attrib, _A_SUBDIR ))
			continue;

		stringlistappend( list, n_file.name );
	}

	_findclose( hFile );
#else // !XASH_WIN32
	DIR *dir = opendir( path );

	if( !dir )
		return;

	// iterate through the directory
	struct dirent *entry;
	while(( entry = readdir( dir )))
	{
#if HAVE_DIRENT_D_TYPE
		if( dirs_only && entry->d_type != DT_DIR && entry->d_type != DT_LNK && entry->d_type != DT_UNKNOWN )
			continue;
#endif // HAVE_DIRENT_D_TYPE

		stringlistappend( list, entry->d_name );
	}

	closedir( dir );
#endif // !XASH_WIN32

#if XASH_DOS4GW
	// convert names to lowercase because 8.3 always in CAPS
	listlowercase( list );
#endif // XASH_DOS4GW
}

/*
====================
FS_PathToWideChar

Converts input UTF-8 string to wide char string.
====================
*/
MAYBE_UNUSED static const wchar_t *FS_PathToWideChar( const char *path )
{
#if XASH_WIN32
	static wchar_t pathBuffer[MAX_PATH];
	MultiByteToWideChar( CP_UTF8, 0, path, -1, pathBuffer, MAX_PATH );
	return pathBuffer;
#endif
	return L"";
}

/*
============
FS_CreatePath

Only used for FS_Open.
============
*/
void FS_CreatePath( char *path )
{
	for( char *ofs = path + 1; *ofs; ofs++ )
	{
		if( *ofs == '/' || *ofs == '\\' )
		{
			// create the directory
			char save = *ofs;
			*ofs = 0;
#if XASH_WIN32
			_mkdir( path ); // use _wmkdir maybe?
#else // !XASH_WIN32
			mkdir( path, S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH );
#endif // !XASH_WIN32
			*ofs = save;
		}
	}
}

/*
====================
FS_SysFileTime

Internal function used to determine filetime
====================
*/
int FS_SysFileTime( const char *filename )
{
#if XASH_WIN32
	struct _stat buf;
	if( _wstat( FS_PathToWideChar( filename ), &buf ) < 0 )
#else
	struct stat buf;
	if( stat( filename, &buf ) < 0 )
#endif
		return -1;

	return buf.st_mtime;
}

/*
==================
FS_SysFileExists

Look for a file in the filesystem only
==================
*/
qboolean FS_SysFileExists( const char *path )
{
#if XASH_WIN32
	struct _stat buf;
	if( _wstat( FS_PathToWideChar( path ), &buf ) < 0 )
#else // !XASH_WIN32
	struct stat buf;
	if( stat( path, &buf ) < 0 )
#endif // !XASH_WIN32
		return false;

	return S_ISREG( buf.st_mode );
}

/*
==================
FS_SysFolderExists

Look for a existing folder
==================
*/
qboolean FS_SysFolderExists( const char *path )
{
#if XASH_WIN32
	struct _stat buf;
	if( _wstat( FS_PathToWideChar( path ), &buf ) < 0 )
#else
	struct stat buf;
	if( stat( path, &buf ) < 0 )
#endif
		return false;

	return S_ISDIR( buf.st_mode );
}

/*
==============
FS_SysFileOrFolderExists

Check if filesystem entry exists at all, don't mind the type
==============
*/
qboolean FS_SysFileOrFolderExists( const char *path )
{
#if XASH_WIN32
	struct _stat buf;
	return _wstat( FS_PathToWideChar( path ), &buf ) >= 0;
#else
	struct stat buf;
	return stat( path, &buf ) >= 0;
#endif
}

/*
====================
FS_SysOpen

Internal function used to create a file_t and open the relevant non-packed file on disk
====================
*/
file_t *FS_SysOpen( const char *filepath, const char *mode )
{
	file_t *file;
	int mod, opt, fd = -1;
	qboolean memfile = false;
	uint ind;

	// Parse the mode string
	switch( mode[0] )
	{
	case 'r': // read
		mod = O_RDONLY;
		opt = 0;
		break;
	case 'w': // write
		mod = O_WRONLY;
		opt = O_CREAT | O_TRUNC;
		break;
	case 'a': // append
		mod = O_WRONLY;
		opt = O_CREAT | O_APPEND;
		break;
	case 'e': // edit
		mod = O_WRONLY;
		opt = O_CREAT;
		break;
	default:
		return NULL;
	}

	for( ind = 1; mode[ind] != '\0'; ind++ )
	{
		switch( mode[ind] )
		{
		case '+':
			mod = O_RDWR;
			break;
		case 'b':
			opt |= O_BINARY;
			break;
		default:
			break;
		}
	}

	// the 'm' flag let's user to create temporary file in memory
	// through so-called "anonymous files"
	if( Q_strchr( mode, 'm' ))
	{
#if HAVE_MEMFD_CREATE
		fd = memfd_create( filepath, MFD_CLOEXEC | MFD_NOEXEC_SEAL );

		// through fcntl() and MFD_ALLOW_SEALING we could enforce
		// read-write flags but we don't really care about them yet
		if( fd < 0 )
			Con_Printf( S_WARN "%s: can't create anonymous file %s: %s\n", __func__, filepath, strerror( errno ));
		else
			memfile = true;
#endif
		// if it's unsupported, we can open it on disk
	}

	if( fd < 0 )
	{
#if XASH_WIN32
		fd = _wopen( FS_PathToWideChar( filepath ), mod | opt, 0666 );
#else // !XASH_WIN32
		fd = open( filepath, mod | opt, 0666 );
#endif // !XASH_WIN32
	}

	if( fd < 0 )
	{
		if( errno != ENOENT )
			Con_Printf( S_ERROR "%s: can't open file %s: %s\n", __func__, filepath, strerror( errno ));

		return NULL;
	}

#if XASH_GAMECUBE
	if( Sys_CheckParm( "-gcnewgame" ))
		Con_Reportf( "Xash3D GameCube: FS_SysOpen path=%s mode=%s\n", filepath, mode );
#endif

	file = (file_t *)Mem_Calloc( fs_mempool, sizeof( *file ));
#if XASH_GAMECUBE
	/* G278: post-G36 FileSystem pool is often exhausted (~2 KiB file_t soft-fails).
	 * Intro VO + CapFaces tip-safe SFX need an open fd; try libc, then static slots.
	 * Listen/WorldDL boots use -gcmap (not -gcnewgame) — same tip starvation. */
	if( !file && FS_GCLowMemBoot())
	{
		const qboolean tip_sfx =
			( Q_stristr( filepath, "/media/sfx_" ) != NULL )
			|| ( Q_stristr( filepath, "/sound/weapons/" ) != NULL )
			|| ( Q_stristr( filepath, "/sound/player/pl_step" ) != NULL )
			|| ( Q_stristr( filepath, "/sound/buttons/button10" ) != NULL )
			|| ( Q_stristr( filepath, "/sound/common/wpn_" ) != NULL );
		const qboolean intro_vo = Q_stristr( filepath, "/media/" )
			&& ( Q_stristr( filepath, "c0a0_tr_" ) || Q_stristr( filepath, "ttrain1" ));

		file = (file_t *)calloc( 1, sizeof( *file ));
		if( file )
		{
			SetBits( file->flags, FILE_SYS_MALLOC );
			Con_Reportf( "Xash3D GameCube: G278 FS_SysOpen malloc fallback path=%s\n", filepath );
		}
		else if( intro_vo || tip_sfx )
		{
			int i;
			for( i = 0; i < 2; i++ )
			{
				if( s_gc_intro_file_busy[i] )
					continue;
				memset( &s_gc_intro_file[i], 0, sizeof( s_gc_intro_file[i] ));
				file = &s_gc_intro_file[i];
				s_gc_intro_file_busy[i] = true;
				g_gc_intro_file_busy = true;
				SetBits( file->flags, FILE_SYS_MALLOC );
				SetBits( file->flags, FILE_GC_INTRO_STATIC );
				Con_Reportf( "Xash3D GameCube: G278 FS_SysOpen static slot=%d path=%s\n", i, filepath );
				break;
			}
		}
		else if( !s_gc_bsp_file_busy && Q_stristr( filepath, "/maps/" ))
		{
			memset( &s_gc_bsp_file, 0, sizeof( s_gc_bsp_file ));
			file = &s_gc_bsp_file;
			s_gc_bsp_file_busy = true;
			SetBits( file->flags, FILE_GC_BSP_STATIC );
			Con_Reportf( "Xash3D GameCube: G278 FS_SysOpen BSP static fallback path=%s\n", filepath );
		}
	}
#endif
	if( !file )
	{
		close( fd );
		return NULL;
	}
	file->filetime = memfile ? 0 : FS_SysFileTime( filepath );
	file->ungetc = EOF;
	file->handle = fd;

	if( !memfile )
		FS_BackupFileName( file, filepath, mod | opt );

	file->searchpath = NULL;
	file->real_length = lseek( file->handle, 0, SEEK_END );

	// uncomment do disable write
	//if( opt & O_CREAT )
	//	return NULL;

	// For files opened in append mode, we start at the end of the file
	if( opt & O_APPEND )
		file->position = file->real_length;
	else
		lseek( file->handle, 0, SEEK_SET );

	return file;
}

/*
====================
FS_OpenHandle

====================
*/
file_t *FS_OpenHandle( searchpath_t *searchpath, int handle, fs_offset_t offset, fs_offset_t len )
{
	file_t *file = (file_t *)Mem_Calloc( fs_mempool, sizeof( file_t ));

#if XASH_GAMECUBE
	/* A pk3 member (the smoke BSP lives in gamecube-bootstrap.pk3) needs a
	 * file_t before any byte can be read into the map-load buffer. The pool
	 * request is ~2 KiB and soft-fails once the heap is under that. libc
	 * malloc hits the same heap. A map-sized member, a -gcnewgame boot, or a
	 * studio mesh then takes the one static slot. Other small members stay
	 * off it so a BSP reload can still open. */
	if( !file && FS_GCLowMemBoot())
	{
		file = (file_t *)calloc( 1, sizeof( *file ));
		if( file )
		{
			SetBits( file->flags, FILE_SYS_MALLOC );
			Con_Reportf( "Xash3D GameCube: FS_OpenHandle malloc fallback offset=%lu len=%lu\n",
				(unsigned long)offset, (unsigned long)len );
		}
		else if( !s_gc_bsp_file_busy
			&& ( Sys_CheckParm( "-gcnewgame" )
				|| len >= (fs_offset_t)( 64 * 1024 )
				|| FS_GCOpeningIsStudio() ))
		{
			memset( &s_gc_bsp_file, 0, sizeof( s_gc_bsp_file ));
			file = &s_gc_bsp_file;
			s_gc_bsp_file_busy = true;
			SetBits( file->flags, FILE_GC_BSP_STATIC );
			if( fs_gc_opening_name && fs_gc_opening_name[0] )
				Con_Reportf( "Xash3D GameCube: FS_OpenHandle BSP static slot offset=%lu len=%lu name=%s\n",
					(unsigned long)offset, (unsigned long)len, fs_gc_opening_name );
			else
				Con_Reportf( "Xash3D GameCube: FS_OpenHandle BSP static slot offset=%lu len=%lu\n",
					(unsigned long)offset, (unsigned long)len );
		}
		/* A world texture pack opens while its BSP still holds the slot
		 * above (c0a0e, 2.57 KiB free). It is read and closed before the
		 * load goes on, so it can borrow one of the static VO slots. */
		if( !file && fs_gc_opening_name && !Q_strnicmp( fs_gc_opening_name, "media/wt_", 9 ))
		{
			int i;
			for( i = 0; i < 2 && s_gc_intro_file_busy[i]; i++ );
			if( i < 2 )
			{
				memset( &s_gc_intro_file[i], 0, sizeof( s_gc_intro_file[i] ));
				file = &s_gc_intro_file[i];
				s_gc_intro_file_busy[i] = true;
				g_gc_intro_file_busy = true;
				SetBits( file->flags, FILE_SYS_MALLOC );
				SetBits( file->flags, FILE_GC_INTRO_STATIC );
				Con_Reportf( "Xash3D GameCube: FS_OpenHandle pack static slot=%d name=%s\n",
					i, fs_gc_opening_name );
			}
		}
	}
#endif

	if( !file )
		return NULL;

#ifdef XASH_REDUCE_FD
	file->backup_position = offset;
	file->backup_path = copystring( syspath );
	file->backup_options = O_RDONLY|O_BINARY;
	file->handle = -1;
#else // !XASH_REDUCE_FD
#ifdef HAVE_DUP
	file->handle = dup( handle );
#else // !HAVE_DUP
	file->handle = open( searchpath->filename, O_RDONLY|O_BINARY );
#endif // !HAVE_DUP

	if( file->handle < 0 )
	{
#if XASH_GAMECUBE
		/* dup can fail when MEM1 is this tight. Reading still works if this
		 * handle shares the archive fd and seeks before every read. */
		if( handle >= 0 && ( FBitSet( file->flags, FILE_GC_BSP_STATIC )
			|| FBitSet( file->flags, FILE_SYS_MALLOC )))
		{
			file->handle = handle;
			SetBits( file->flags, FILE_GC_BORROWED_FD );
			Con_Reportf( "Xash3D GameCube: FS_OpenHandle shares archive fd offset=%lu len=%lu\n",
				(unsigned long)offset, (unsigned long)len );
		}
		else
#endif
		{
			Con_Printf( S_ERROR "%s: couldn't create fd for %s:0x%lx: %s\n", __func__, searchpath->filename, (long)offset, strerror( errno ));
#if XASH_GAMECUBE
			FS_GCDropOpened( file );
#else
			Mem_Free( file );
#endif
			return NULL;
		}
	}

	if( lseek( file->handle, offset, SEEK_SET ) == -1 )
	{
#if XASH_GAMECUBE
		FS_GCDropOpened( file );
#else
		close( file->handle );
		Mem_Free( file );
#endif
		return NULL;
	}
#endif // !XASH_REDUCE_FD

	file->real_length = len;
	file->offset = offset;
	file->position = 0;
	file->ungetc = EOF;
	file->searchpath = searchpath;

	return file;
}

/*
==================
FS_SetCurrentDirectory

Sets current directory, path should be in UTF-8 encoding
TODO: make this non-fatal
==================
*/
int FS_SetCurrentDirectory( const char *path )
{
#if XASH_WIN32
	if( !SetCurrentDirectoryW( FS_PathToWideChar( path )))
	{
		const DWORD fm_flags = FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS | FORMAT_MESSAGE_MAX_WIDTH_MASK;
		DWORD errorcode;
		wchar_t wide_buf[1024];
		char buf[1024];

		FormatMessageW( fm_flags, NULL, GetLastError(), 0, wide_buf, sizeof( wide_buf ) / sizeof( wide_buf[0] ), NULL );
		Q_UTF16ToUTF8( buf, sizeof( buf ), wide_buf, sizeof( wide_buf ) / sizeof( wide_buf[0] ));

		Sys_Error( "Changing directory to %s failed: %s\n", path, buf );
		return false;
	}
#elif XASH_POSIX
	if( chdir( path ) < 0 )
	{
		Sys_Error( "Changing directory to %s failed: %s\n", path, strerror( errno ));
		return false;
	}
#else
	// it may be fine for some systems to skip chdir
	Con_Printf( "%s: not implemented, ignoring...\n", __func__ );
	return true;
#endif

	Con_Printf( "%s is working directory now\n", path );
	return true;
}
