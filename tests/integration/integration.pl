#!/usr/bin/env perl
#
# Integration tests for emuxfs.
#
# These tests mount a real FUSE filesystem, so they require root and a working
# /dev/fuse0.  Everything is created inside a private temporary sandbox; the
# script refuses to run unless it can prove that the sandbox is inside the
# intended temporary base.  No pre-existing path is ever read, written or
# removed.
#
# See TESTING.md.

use strict;
use warnings;

use Cwd           qw(getcwd);
use File::Compare qw(compare);
use File::Copy    qw(copy);
use File::Path    qw(make_path remove_tree);
use File::Temp    qw(tempdir);
use List::Util    qw(first);
use POSIX         qw(WNOHANG);
use Time::HiRes   ();

my $EMUXFS = $ENV{EMUXFS} // ( getcwd() . "/emuxfs" );

if ( !-x $EMUXFS ) {
    print {*STDERR} "emuxfs binary not found at $EMUXFS (set EMUXFS=...)\n";
    exit 2;
}

if ( $> != 0 ) {
    print {*STDERR} "SKIP: integration tests require root\n";
    exit 0;
}

if ( !-c "/dev/fuse0" ) {
    print {*STDERR} "SKIP: /dev/fuse0 is not available\n";
    exit 0;
}

my $tmpbase = $ENV{TMPDIR} // "/tmp";
$tmpbase =~ s{/+$}{}x;

# tempdir() appends the template; the result is a fresh directory.
my $sandbox = tempdir( "emuxfs-test.XXXXXX", DIR => $tmpbase, CLEANUP => 0 );

# Prove we are inside the intended temporary base before doing anything else.
# \Q...\E quotes the base so regex metacharacters in the path cannot widen it.
if ( $sandbox !~ m{\A\Q$tmpbase\E/[^/]+\z}x ) {
    print {*STDERR} "Refusing to run: sandbox '$sandbox' is outside '$tmpbase'\n";
    exit 2;
}

my $dev_a    = "$sandbox/dev_a";
my $dev_b    = "$sandbox/dev_b";
my $dev_c    = "$sandbox/dev_c";
my $mp       = "$sandbox/mp";
my $work     = "$sandbox/work";
my $mounted  = 0;
my $failures = 0;
my $daemon_pid;

# Record a test failure without aborting immediately.  The END block converts
# any recorded failure into a nonzero process status, so all checks still run.
sub fail {
    my ($msg) = @_;
    print {*STDERR} "FAIL: $msg\n";
    $failures++;
    return;
}

# Return true only for a path below the private temporary base.  The component
# after the base may not contain a slash, which keeps recursive deletion scoped
# to the directory created by this test.
sub in_sandbox {
    my ($path) = @_;
    return defined($path) && $path =~ m{\A\Q$tmpbase\E/[^/]}x;
}

my $cleaned = 0;

sub cleanup {
    return if $cleaned++;
    if ($mounted) {
        system( "umount", $mp );
        $mounted = 0;
    }
    if ( defined $daemon_pid ) {
        kill( "TERM", $daemon_pid );
        waitpid( $daemon_pid, 0 );
        $daemon_pid = undef;
    }

    # Re-prove the sandbox before removing anything.
    if ( defined($sandbox) && in_sandbox($sandbox) ) {
        my $err;
        remove_tree( $sandbox, { safe => 1, error => \$err } );
        if ( $err && @{$err} ) {
            print {*STDERR} "cleanup: could not remove $sandbox\n";
        }
    }
    else {
        print {*STDERR} "Refusing to remove '" . ( $sandbox // "undef" ) . "'\n";
    }
    return;
}

END {
    cleanup();

    # Even if a helper exits early, a recorded failure must not produce a
    # successful process status.
    exit 1 if defined($failures) && $failures > 0;
}
local $SIG{INT} = local $SIG{TERM} = sub { cleanup(); exit 130 };

# Run a command with list-form system(3) and return the raw wait status.  No
# shell expands the arguments.
sub run {
    my (@cmd) = @_;
    system(@cmd);
    return $?;
}

# Run a command and record a failure when it exits nonzero.  The command's
# output is left visible so a failing integration case can be diagnosed.
sub must_run {
    my ( $what, @cmd ) = @_;
    my $st = run(@cmd);
    if ( $st != 0 ) {
        my $code = $st >> 8;
        fail("$what failed (exit $code): @cmd");
        return 0;
    }
    return 1;
}

# Capture the output of a command as chomped lines plus its raw wait status.
sub capture {
    my (@cmd) = @_;
    open( my $fh, q{-|}, @cmd ) or do {
        fail("cannot execute @cmd: $!");
        return ( [], -1 );
    };
    my @lines = <$fh>;
    close($fh);
    my $st = $?;
    chomp @lines;
    return ( \@lines, $st );
}

# Read a whole file as one scalar; Perl's chomp/length/substr give the caller
# precise control over the exact bytes.
sub slurp {
    my ($path) = @_;
    open( my $fh, "<", $path ) or return;
    local $/ = undef;
    my $data = <$fh>;
    close($fh) or return;
    return $data;
}

sub subdir {
    my ( $base, @parts ) = @_;
    return join( q{/}, $base, @parts );
}

# The FUSE daemon clears 'mounted' in state.db asynchronously, after umount(8)
# returns.  Wait until the device is clean so that a following command (audit,
# heal, mount) does not race the daemon's teardown.
sub wait_state_clean {
    my ($dev) = @_;
    for ( my $i = 0 ; $i < 500 ; $i++ ) {
        my $db = slurp("$dev/.muxfs/state.db");
        if ( defined($db) && length($db) == 40 ) {
            my @f = unpack( "Q<5", $db );
            return 1 if $f[1] == 0 && $f[2] == 0 && $f[3] == 0;
        }
        Time::HiRes::sleep(0.02);
    }
    return 0;
}

# Read the mounted field from a raw 40-byte state.db record.  Returns -1 if the
# file is missing or malformed, which callers treat as a failed precondition.
sub state_mounted {
    my ($dev) = @_;
    my $db = slurp("$dev/.muxfs/state.db");
    return -1 unless defined($db) && length($db) == 40;
    my @f = unpack( "Q<5", $db );
    return $f[1];
}

# Start the FUSE daemon in the foreground as a child, wait until it logs that it
# entered fuse_loop(), and retain its PID for cleanup.  Readiness is required:
# returning success before the mount exists would make every later operation
# fail for an unrelated reason.
sub mount_array {
    my $mlog  = "$sandbox/mount-fg.log";
    my $ready = 0;

    # Remove any previous log so readiness below cannot be satisfied by a
    # stale "entering fuse_loop" line from an earlier mount.
    unlink($mlog);

    # Use fork/exec rather than a shell string so paths are passed as
    # arguments and the daemon has a pid that cleanup can reap.
    my $pid = fork();
    if ( !defined $pid ) {
        fail("cannot fork mount daemon: $!");
        return 0;
    }
    if ( $pid == 0 ) {
        open( STDOUT, ">",  $mlog )    or POSIX::_exit(127);
        open( STDERR, ">&", \*STDOUT ) or POSIX::_exit(127);
        $ENV{EMUXFS_TRACE} = 1;
        exec( $EMUXFS, "mount", "-f", $mp, $dev_a, $dev_b )
          or POSIX::_exit(127);
    }
    $daemon_pid = $pid;
    $mounted    = 1;

    # Wait until the daemon has entered its event loop.  A timeout is a hard
    # failure; returning success here would let every later check fail for the
    # wrong reason.
    for ( my $i = 0 ; $i < 500 ; $i++ ) {
        my $l = slurp($mlog);
        if ( defined($l) && $l =~ /entering fuse_loop/ ) {
            $ready = 1;
            last;
        }
        Time::HiRes::sleep(0.02);
    }
    if ( !$ready ) {
        fail("mount daemon did not enter fuse_loop");
        return 0;
    }
    return 1;
}

# Unmount, reap the daemon, and wait for both devices to report a clean state.
# The daemon updates state.db asynchronously, so operations such as audit or a
# following mount must not start until this wait succeeds.
sub unmount_array {
    must_run( "umount", "umount", $mp );
    $mounted = 0;
    if ( defined $daemon_pid ) {
        waitpid( $daemon_pid, 0 );
        $daemon_pid = undef;
    }
    my $clean_a = wait_state_clean($dev_a);
    my $clean_b = wait_state_clean($dev_b);
    if ( !$clean_a || !$clean_b ) {
        fail("dev_a not clean after umount") unless $clean_a;
        fail("dev_b not clean after umount") unless $clean_b;
        my $l = slurp("$sandbox/mount-fg.log");
        if ( defined($l) ) {
            my @ln = split( /\n/x, $l );
            my @t  = @ln > 200 ? @ln[ -200 .. -1 ] : @ln;
            print "diag: daemon trace tail:\n", join( "\n", @t ), "\n";
        }
        system("ps -ax");
    }
    return;
}

# ---------------------------------------------------------------------------

format_arrays();
basic_operations();
refuse_second_mount();
file_operations();
modes_mirrored();
directory_rename();
boundary_sizes();
append_full_block();
unaligned_write();
partial_reads();
truncate_grow();
deep_tree();
odd_names();
heal_content();
heal_missing();
open_fallback();
rename_checks();
data_update_modes();
heal_timestamps();
heal_symlink();
remount_cycle();
repeated_cycles();
audit_read_only();
audit_corruption();
heal_repairs();
sync_replacement();
hard_links_refused();
intermediate_symlink_safety();
sync_source_revisions();
report_version();

if ( $failures != 0 ) {
    print {*STDERR} "$failures integration test(s) failed\n";
    exit 1;
}
print "All integration tests passed\n";
exit 0;

# ---------------------------------------------------------------------------

sub format_arrays {
    make_path( $dev_a, $dev_b, $dev_c, $mp, $work );

    print "== format\n";
    must_run( "format", $EMUXFS, "format", "-a", "sha1", $dev_a, $dev_b )
      or exit 1;
    return;
}

sub basic_operations {
    print "== basic operations\n";
    mount_array() or exit 1;

    must_run( "touch",   "touch", "$mp/reg" );
    must_run( "mkdir",   "mkdir", "$mp/dir" );
    must_run( "symlink", "ln",    "-s", "target", "$mp/lnk" );
    fail("reg not mirrored to a") unless -f "$dev_a/reg";
    fail("reg not mirrored to b") unless -f "$dev_b/reg";
    fail("dir not mirrored")      unless -d "$dev_a/dir";
    fail("lnk not mirrored")      unless -l "$dev_a/lnk";

    open( my $rfh, ">", "$mp/reg" ) or fail("write reg: $!");
    print {$rfh} "foo\n";
    close($rfh) or fail("write reg: $!");
    fail("read-back content") unless ( slurp("$mp/reg")    // q{} ) eq "foo\n";
    fail("mirror a content")  unless ( slurp("$dev_a/reg") // q{} ) eq "foo\n";
    fail("mirror b content")  unless ( slurp("$dev_b/reg") // q{} ) eq "foo\n";

    # st_blocks is reported in 512-byte units, not emuxfs blocks.
    {
        my @st = stat("$mp/reg");
        fail("cannot stat reg")              unless @st;
        fail("st_blocks has the wrong unit") unless $st[12] == 1;
    }
    return;
}

sub refuse_second_mount {
    print "== a second mount of the same array is refused\n";
    {
        my $mp2 = "$sandbox/mp2";
        must_run( "mkdir mp2", "mkdir", $mp2 );
        my $pid = fork();
        if ( !defined $pid ) {
            fail("fork: $!");
        }
        elsif ( $pid == 0 ) {
            open( STDOUT, ">",  "$sandbox/mp2.log" ) or POSIX::_exit(127);
            open( STDERR, ">&", \*STDOUT )           or POSIX::_exit(127);

            # Do not run the parent's END cleanup in the child if exec fails.
            exec( $EMUXFS, "mount", "-f", $mp2, $dev_a, $dev_b )
              or POSIX::_exit(127);
        }
        else {

            # Wait for the refusal; if it instead mounted, that is the failure.
            my $reaped = 0;
            for ( my $i = 0 ; $i < 250 ; $i++ ) {
                if ( waitpid( $pid, WNOHANG ) == $pid ) { $reaped = 1; last; }
                Time::HiRes::sleep(0.02);
            }
            if ( !$reaped ) {
                fail("a second mount of a mounted array was not refused");
                kill( "TERM", $pid );
                waitpid( $pid, 0 );
                system("umount -f $mp2 >/dev/null 2>&1");
            }
        }
        fail("first mount damaged by the refused second mount")
          unless ( slurp("$mp/reg") // q{} ) eq "foo\n";
    }
    return;
}

sub file_operations {
    open( my $tfh, ">", "$mp/reg" ) or fail("truncate reg: $!");
    close($tfh)                     or fail("truncate reg: $!");
    fail("truncate left content") if -s "$mp/reg";

    must_run( "rename", "mv", "$mp/reg", "$mp/reg2" );
    fail("rename not mirrored") unless -f "$dev_a/reg2";

    # Renaming over an existing name must clear the replaced node's
    # metadata/assignment as well as replace the directory entry.
    open( my $rfh, ">", "$mp/reg3" ) or fail("create rename target: $!");
    print {$rfh} "replacement\n";
    close($rfh) or fail("create rename target: $!");
    must_run( "rename over existing", "mv", "$mp/reg3", "$mp/reg2" );
    fail("rename over existing not mirrored")
      unless ( slurp("$dev_a/reg2") // q{} ) eq "replacement\n";
    fail("rename over existing not mirrored to b")
      unless ( slurp("$dev_b/reg2") // q{} ) eq "replacement\n";

    must_run( "unlink", "rm", "$mp/reg2" );
    fail("unlink not mirrored") if -e "$dev_a/reg2";
    must_run( "rmdir", "rmdir", "$mp/dir" );
    must_run( "symlink retarget", "ln", "-sf", "other", "$mp/lnk" );
    my $target = readlink("$mp/lnk");
    $target = q{} unless defined $target;
    fail("readlink after retarget") unless $target eq "other";
    return;
}

sub modes_mirrored {
    print "== modes are mirrored\n";
    {
        open( my $mfh, ">", "$mp/mode" ) or fail("create mode: $!");
        print {$mfh} "mode\n";
        close($mfh) or fail("create mode: $!");
        must_run( "chmod 0640", "chmod", "0640", "$mp/mode" );
        run("sync");
        my @a = stat("$dev_a/mode");
        my @b = stat("$dev_b/mode");
        fail("cannot stat mode copies") unless @a && @b;
        fail("mode not mirrored to a") unless ( $a[2] & oct(7777) ) == oct(640);
        fail("mode not mirrored to b") unless ( $b[2] & oct(7777) ) == oct(640);
    }
    return;
}

sub directory_rename {
    print "== directory rename\n";
    {
        must_run( "mkdir z", "mkdir", "$mp/z" );
        open( my $zfh, ">", "$mp/z/f" ) or fail("create z/f: $!");
        print {$zfh} "z\n";
        close($zfh) or fail("create z/f: $!");
        must_run( "mv z z2", "mv", "$mp/z", "$mp/z2" );
        if ( !-f "$dev_a/z2/f" || -e "$dev_a/z" ) {
            fail("dir rename not mirrored a");
        }
        fail("dir rename not mirrored b") unless -f "$dev_b/z2/f";
        fail("dir rename content") unless ( slurp("$mp/z2/f") // q{} ) eq "z\n";
    }
    return;
}

sub boundary_sizes {
    print "== boundary sizes\n";
    foreach my $sz ( 0, 1, 4095, 4096, 4097, 8191, 8192, 8193, 65_537 ) {
        my $src = "$work/sz";
        must_run(
            "dd $sz", "dd", "if=/dev/urandom", "of=$src",
            "bs=1",   "count=$sz"
        );
        must_run( "copy size $sz", "cp", $src, "$mp/sz" );
        run("sync");
        fail("mirror a mismatch size $sz") if compare( $src, "$dev_a/sz" ) != 0;
        fail("mirror b mismatch size $sz") if compare( $src, "$dev_b/sz" ) != 0;
        fail("read mismatch size $sz")     if compare( $src, "$mp/sz" ) != 0;
        must_run( "remove size $sz", "rm", "-f", "$mp/sz" );
    }
    return;
}

sub append_full_block {
    print "== append after a full block\n";
    my $block = 'x' x 4096;
    open my $out, '>', "$mp/append" or die "open append: $!";
    print {$out} $block or die "write block: $!";
    close $out or die "close block: $!";
    must_run( "sync block", "sync" );
    open my $tail, '>>', "$mp/append" or die "reopen append: $!";
    print {$tail} 'tail' or die "write tail: $!";
    close $tail or die "close tail: $!";
    must_run( "sync tail", "sync" );
    foreach my $dir ( $dev_a, $dev_b, $mp ) {
        fail("append after a full block in $dir")
          unless ( slurp("$dir/append") // q{} ) eq ( $block . 'tail' );
    }
    must_run( "remove append", "rm", "$mp/append" );
    return;
}

sub unaligned_write {
    print "== in-place write at a non-block-aligned offset\n";
    {
        my $in  = "$work/unaligned.in";
        my $exp = "$work/unaligned.exp";

        # Deterministic 10000-byte content (three blocks, the last partial).
        open( my $ifh, ">", $in ) or fail("create unaligned.in: $!");
        for ( my $i = 0 ; $i < 10_000 ; $i += 100 ) {
            printf $ifh "%0100d", $i;
        }
        close($ifh) or fail("create unaligned.in: $!");

        must_run( "copy unaligned in",  "cp", $in, "$mp/unaligned" );
        must_run( "copy unaligned exp", "cp", $in, $exp );

        # Overwrite [4000, 4100) in place, both through the mount and in the
        # local expected copy.  sysseek/syswrite use exactly that offset, which
        # exercises the write path for a block it starts inside.
        my $patch = "Z" x 100;
        foreach my $path ( "$mp/unaligned", $exp ) {
            open( my $fh, "+<", $path ) or do {
                fail("open $path: $!");
                next;
            };
            sysseek( $fh, 4000, 0 )        or fail("seek $path: $!");
            syswrite( $fh, $patch ) == 100 or fail("write $path: $!");
            close($fh)                     or fail("close $path: $!");
        }

        run("sync");
        fail("unaligned write lost through the mount")
          if compare( "$mp/unaligned", $exp ) != 0;
        fail("unaligned write not mirrored to a")
          if compare( "$dev_a/unaligned", $exp ) != 0;
        fail("unaligned write not mirrored to b")
          if compare( "$dev_b/unaligned", $exp ) != 0;
    }
    return;
}

sub partial_reads {
    print "== partial reads of a large file\n";
    {
        # The checksum tree is addressed by whole 4096-byte blocks, so a read
        # whose end does not fall on a block boundary must not copy the rest of
        # the block: doing so exceeds the requested length and the caller's
        # buffer.
        my $in = "$work/partial.in";
        open( my $ifh, ">", $in ) or fail("create partial.in: $!");
        for ( my $i = 0 ; $i < 10_000 ; $i += 100 ) {
            printf $ifh "%0100d", $i;
        }
        close($ifh) or fail("create partial.in: $!");

        my $whole = slurp($in);
        must_run( "copy partial in", "cp", $in, "$mp/partial" );

        foreach
          my $case ( [ 0, 100 ], [ 4000, 100 ], [ 4096, 100 ], [ 8192, 1 ] )
        {
            my ( $off, $len ) = @{$case};
            open( my $fh, "<", "$mp/partial" ) or do {
                fail("open partial ($off,$len): $!");
                next;
            };
            binmode($fh);
            if ( !defined sysseek( $fh, $off, 0 ) ) {
                fail("seek partial ($off,$len): $!");
                close($fh) or fail("close partial: $!");
                next;
            }
            my $buf = q{};
            my $got = sysread( $fh, $buf, $len );
            close($fh) or fail("close partial: $!");
            if ( !defined($got) || $got != $len ) {
                fail( "partial read ($off,$len) returned "
                      . ( defined($got) ? $got : "error" ) );
                next;
            }
            if ( substr( $whole, $off, $len ) ne $buf ) {
                fail("partial read ($off,$len) content");
            }
        }
        must_run( "remove partial", "rm", "-f", "$mp/partial" );
    }
    return;
}

sub truncate_grow {
    print "== truncate grows a small file into a sparse large file\n";
    truncate_grow_small();
    truncate_grow_large();
    truncate_shrink();
    must_run( "remove grow", "rm", "-f", "$mp/grow" );
    return;
}

sub truncate_grow_small {

    # Growing a file that fits in one block to a size beyond one block
    # rebuilds the checksum tree; the bytes past the old end are a hole of
    # zeroes.  Exercise truncate(2) directly rather than a write.
    open( my $sfh, ">", "$mp/grow" ) or fail("create grow: $!");
    print {$sfh} "hello";
    close($sfh) or fail("create grow: $!");
    if ( !truncate( "$mp/grow", 10_000 ) ) {
        fail("truncate grow: $!");
    }
    else {
        my $data = slurp("$mp/grow");
        fail("grow size") unless defined($data) && length($data) == 10_000;
        if ( defined($data) && length($data) == 10_000 ) {
            fail("grow lost the original prefix")
              unless substr( $data, 0, 5 ) eq "hello";
            fail("grow hole is not zero")
              unless substr( $data, 5 ) eq ( "\0" x 9995 );
        }
    }
    return;
}

sub truncate_grow_large {

    # A file that already spans several blocks exercises the in-place
    # checksum-tree resize, both growing and shrinking.
    if ( !truncate( "$mp/grow", 30_000 ) ) {
        fail("truncate large grow: $!");
    }
    else {
        my $data = slurp("$mp/grow");
        fail("large grow size")
          unless defined($data) && length($data) == 30_000;
        if ( defined($data) && length($data) == 30_000 ) {
            fail("large grow lost the prefix")
              unless substr( $data, 0, 5 ) eq "hello";
            fail("large grow hole is not zero")
              unless substr( $data, 5 ) eq ( "\0" x 29_995 );
        }
    }
    return;
}

sub truncate_shrink {
    if ( !truncate( "$mp/grow", 6000 ) ) {
        fail("truncate shrink: $!");
    }
    else {
        my $data = slurp("$mp/grow");
        fail("shrink size") unless defined($data) && length($data) == 6000;
        if ( defined($data) && length($data) == 6000 ) {
            fail("shrink lost the prefix")
              unless substr( $data, 0, 5 ) eq "hello";
            fail("shrink tail is not zero")
              unless substr( $data, 5 ) eq ( "\0" x 5995 );
        }
    }
    return;
}

sub deep_tree {
    print "== deep tree\n";
    my $deep = $mp;
    for ( my $i = 0 ; $i < 40 ; $i++ ) {
        $deep = subdir( $deep, "d$i" );
        must_run( "deep mkdir $i", "mkdir", $deep );
    }
    open( my $dfh, ">", "$deep/leaf" ) or fail("deep leaf: $!");
    print {$dfh} "deep\n";
    close($dfh) or fail("deep leaf: $!");
    fail("deep leaf content") unless ( slurp("$deep/leaf") // q{} ) eq "deep\n";
    return;
}

sub odd_names {
    print "== odd but valid names\n";
    foreach my $name ( 'with space', 'a.b.c', '-dash', "\x{fc}n\x{ef}code" ) {

        # Use Perl's sprintf-style length/equality rather than shell quoting.
        open( my $nfh, ">", "$mp/$name" ) or do {
            fail("create '$name': $!");
            next;
        };
        print {$nfh} "$name\n";
        close($nfh) or fail("create '$name': $!");
        my $got = slurp("$mp/$name");
        fail("read '$name'") unless defined($got) && $got eq "$name\n";
    }
    return;
}

sub heal_content {
    print "== self-healing on read (content corruption)\n";
    open( my $hfh, ">", "$mp/healme" ) or fail("create healme: $!");
    print {$hfh} "good\n";
    close($hfh) or fail("create healme: $!");
    run("sync");
    open( my $efh, ">", "$dev_a/healme" ) or fail("corrupt mirror a: $!");
    print {$efh} "evil\n";
    close($efh) or fail("corrupt mirror a: $!");
    fail("self-heal read") unless ( slurp("$mp/healme") // q{} ) eq "good\n";
    fail("self-heal restored a")
      unless ( slurp("$dev_a/healme") // q{} ) eq "good\n";
    return;
}

sub heal_missing {
    print "== self-healing on read (missing node)\n";
    open( my $gfh, ">", "$mp/gone" ) or fail("create gone: $!");
    print {$gfh} "gone\n";
    close($gfh) or fail("create gone: $!");
    run("sync");
    must_run( "remove mirror a copy", "rm", "-f", "$dev_a/gone" );
    fail("restore read") unless ( slurp("$mp/gone") // q{} ) eq "gone\n";
    fail("missing node not restored") unless -f "$dev_a/gone";
    return;
}

sub open_fallback {
    print "== open and opendir fallback to an intact mirror\n";
    must_run( "create fallback directory", "mkdir", "$mp/open-dir" );
    must_run( "remove first directory copy", "rmdir", "$dev_a/open-dir" );
    if ( opendir( my $dh, "$mp/open-dir" ) ) {
        closedir($dh) or fail("close fallback directory: $!");
    }
    else {
        fail("opendir fallback: $!");
    }
    fail("directory not restored") unless -d "$dev_a/open-dir";
    if ( open( my $fh, "<", "$mp/absent-on-all" ) ) {
        close($fh);
        fail("all-missing open succeeded");
    }
    fail("all-missing open created a node")
      if -e "$dev_a/absent-on-all" || -e "$dev_b/absent-on-all";
    # Permit traversal of the private test sandbox by the unprivileged probe.
    chmod( 0755, $sandbox ) or die "chmod test sandbox: $!";
    must_run( "write-only mode", "chmod", "222", "$mp/gone" );
    my $pid = fork();
    die "fork open permission probe: $!" unless defined $pid;
    if ( $pid == 0 ) {
        $) = "65534 65534";
        $> = 65534;
        POSIX::_exit(2) unless $> == 65534;
        my $ok = open( my $fh, ">>", "$mp/gone" );
        close($fh) if $ok;
        POSIX::_exit( $ok ? 0 : 1 );
    }
    waitpid( $pid, 0 );
    fail("unprivileged write-only open") if $? != 0;
    must_run( "deny gone access", "chmod", "000", "$mp/gone" );
    $pid = fork();
    die "fork denied open probe: $!" unless defined $pid;
    if ( $pid == 0 ) {
        $) = "65534 65534";
        $> = 65534;
        POSIX::_exit(2) unless $> == 65534;
        my $ok = open( my $fh, "<", "$mp/gone" );
        close($fh) if $ok;
        POSIX::_exit( $ok ? 1 : 0 );
    }
    waitpid( $pid, 0 );
    fail("permission-denied open unexpectedly succeeded") if $? != 0;
    my %before = map { $_ => slurp("$_/.muxfs/state.db") } ( $dev_a, $dev_b );
    $pid = fork();
    die "fork truncate permission probe: $!" unless defined $pid;
    if ( $pid == 0 ) {
        $) = "65534 65534";
        $> = 65534;
        POSIX::_exit(2) unless $> == 65534;
        POSIX::_exit( truncate( "$mp/gone", 0 ) ? 1 : 0 );
    }
    waitpid( $pid, 0 );
    fail("permission-denied truncate unexpectedly succeeded") if $? != 0;
    for my $dev ( $dev_a, $dev_b ) {
        fail("rejected truncate changed device state")
          unless defined( $before{$dev} ) &&
          ( slurp("$dev/.muxfs/state.db") // q{} ) eq $before{$dev};
    }
    must_run( "restore gone mode", "chmod", "600", "$mp/gone" );
    return;
}

sub rename_checks {
    print "== rename validates permissions and parents before moving names\n";
    my $locked = "$mp/move-locked";
    my $shared = "$mp/move-shared";
    mkdir($locked) or die "mkdir locked: $!";
    mkdir($shared) or die "mkdir shared: $!";
    chmod( 0755, $locked ) or die "chmod locked: $!";
    chown( 65534, 65534, $shared ) or die "chown shared: $!";
    chmod( 0700, $shared ) or die "chmod shared: $!";
    for my $file ( "$locked/file", "$shared/other", "$shared/own" ) {
        open( my $fh, ">", $file ) or die "create rename fixture: $!";
        print {$fh} "test data\n";
        close($fh) or die "close rename fixture: $!";
    }
    chown( 65534, 65534, "$shared/own" ) or die "chown own: $!";
    for my $dir ( "$shared/src", "$shared/dst" ) {
        mkdir($dir) or die "mkdir rename fixture: $!";
        chown( 65534, 65534, $dir ) or die "chown rename fixture: $!";
    }
    chmod( 0755, "$shared/src" ) or die "chmod source: $!";
    chmod( 0555, "$shared/dst" ) or die "chmod destination: $!";
    my %before = map { $_ => slurp("$_/.muxfs/state.db") } ( $dev_a, $dev_b );
    fail("rename with missing parent succeeded")
      if rename( "$locked/file", "$locked/missing/file" );
    fail("rename into descendant succeeded")
      if rename( $locked, "$locked/child" );
    my $pid = fork();
    die "fork rename permission check: $!" unless defined $pid;
    if ( $pid == 0 ) {
        $) = "65534 65534";
        $> = 65534;
        POSIX::_exit(2) unless $> == 65534;
        POSIX::_exit(1) if rename( "$locked/file", "$shared/new" );
        POSIX::_exit(1) if rename( "$shared/own", "$locked/new" );
        POSIX::_exit(1) if rename( "$shared/src", "$shared/dst" );
        POSIX::_exit(0);
    }
    waitpid( $pid, 0 );
    fail("rename permission check failed") if $? != 0;
    for my $dev ( $dev_a, $dev_b ) {
        fail("rejected rename changed device state")
          unless defined( $before{$dev} ) &&
          ( slurp("$dev/.muxfs/state.db") // q{} ) eq $before{$dev};
        for my $file (qw(move-locked/file move-shared/own move-shared/other)) {
            fail("rejected rename lost an entry") unless -f "$dev/$file";
        }
    }
    chmod( 0755, "$shared/dst" ) or die "allow replacement: $!";
    $pid = fork();
    die "fork allowed rename: $!" unless defined $pid;
    if ( $pid == 0 ) {
        $) = "65534 65534";
        $> = 65534;
        POSIX::_exit(2) unless $> == 65534;
        POSIX::_exit(1) unless rename( "$shared/own", "$shared/new" );
        POSIX::_exit( rename( "$shared/src", "$shared/dst" ) ? 0 : 1 );
    }
    waitpid( $pid, 0 );
    fail("allowed rename failed") if $? != 0;
    for my $file ( "$locked/file", "$shared/other", "$shared/new" ) {
        unlink($file) or fail("remove rename fixture: $!");
    }
    rmdir("$shared/dst") or fail("remove directory replacement: $!");
    rmdir($locked) or fail("remove locked: $!");
    rmdir($shared) or fail("remove shared: $!");
    return;
}

sub data_update_modes {
    print "== data updates preserve ordinary modes on both devices\n";
    my $name = "mode-data";
    open( my $fh, ">", "$mp/$name" ) or die "create mode fixture: $!";
    print {$fh} "test data\n";
    close($fh) or die "close mode fixture: $!";
    chown( 65534, 65534, "$mp/$name" ) or die "chown mode fixture: $!";
    # The pledged daemon cannot install special bits. Check refusal and
    # then perform both operations with ordinary owner-only permissions.
    chmod( 0600, "$mp/$name" ) or die "chmod mode fixture: $!";
    fail("special mode reported as installed") if chmod( 06600, "$mp/$name" );
    for my $action (qw(append truncate)) {
        my $pid = fork();
        die "fork mode check: $!" unless defined $pid;
        if ( $pid == 0 ) {
            $) = "65534 65534";
            $> = 65534;
            POSIX::_exit(2) unless $> == 65534;
            if ( $action eq "truncate" ) {
                POSIX::_exit( truncate( "$mp/$name", 1 ) ? 0 : 1 );
            }
            open( my $out, ">>", "$mp/$name" ) or POSIX::_exit(1);
            print {$out} "x" or POSIX::_exit(1);
            POSIX::_exit( close($out) ? 0 : 1 );
        }
        waitpid( $pid, 0 );
        fail("mode fixture update failed") if $? != 0;
        for my $dev ( $dev_a, $dev_b ) {
            my @st = stat("$dev/$name");
            fail("unexpected mode after $action")
              unless @st && ( $st[2] & 07777 ) == 0600;
        }
    }
    unlink("$mp/$name") or fail("remove mode fixture: $!");
    return;
}

sub heal_timestamps {
    print "== self-healing reproduces the source timestamps\n";
    {
        open( my $sfh, ">", "$mp/stamp" ) or fail("create stamp: $!");
        print {$sfh} "stamped\n";
        close($sfh) or fail("create stamp: $!");
        chown( 65534, 65534, "$mp/stamp" ) or die "chown stamp: $!";
        chmod( 0640, "$mp/stamp" ) or die "chmod stamp: $!";
        run("sync");
        must_run( "set stamp time",
            "touch", "-t", "202001020304.05", "$mp/stamp" );
        run("sync");
        my @ref = stat("$dev_b/stamp");
        fail("cannot stat stamp on b") unless @ref;
        open( my $cfh, ">", "$dev_a/stamp" ) or fail("corrupt stamp: $!");
        print {$cfh} "evil\n";
        close($cfh) or fail("corrupt stamp: $!");
        fail("stamp self-heal")
          unless ( slurp("$mp/stamp") // q{} ) eq "stamped\n";
        my @got = stat("$dev_a/stamp");
        fail("cannot stat healed stamp") unless @got;
        fail("healed mtime not reproduced") if $got[9] != $ref[9];
        fail("healed owner or mode not reproduced")
          unless $got[4] == 65534 && $got[5] == 65534 &&
          ( $got[2] & 07777 ) == 0640;
    }
    return;
}

sub heal_symlink {
    print "== self-healing (corrupt symlink)\n";
    must_run( "create slink",    "ln", "-s", "right", "$mp/slink" );
    must_run( "break a slink",   "rm", "-f", "$dev_a/slink" );
    must_run( "corrupt a slink", "ln", "-s", "wrong", "$dev_a/slink" );
    my $sl = readlink("$mp/slink");
    $sl = q{} unless defined $sl;
    fail("symlink self-heal") unless $sl eq "right";
    $sl = readlink("$dev_a/slink");
    $sl = q{} unless defined $sl;
    fail("symlink restored in a") unless $sl eq "right";
    return;
}

sub remount_cycle {
    print "== unmount / remount\n";
    unmount_array();
    mount_array() or exit 1;
    fail("content across remount")
      unless ( slurp("$mp/healme") // q{} ) eq "good\n";
    open( my $pfh, ">", "$mp/post" ) or fail("write after remount: $!");
    print {$pfh} "post-remount\n";
    close($pfh) or fail("write after remount: $!");
    fail("post mirrored") unless -f "$dev_b/post";
    unmount_array();
    return;
}

sub repeated_cycles {
    print "== repeated mount / unmount cycles\n";
    for ( my $i = 0 ; $i < 5 ; $i++ ) {
        mount_array() or exit 1;
        fail("cycle $i content")
          unless ( slurp("$mp/healme") // q{} ) eq "good\n";
        fail("cycle $i post")
          unless ( slurp("$mp/post") // q{} ) eq "post-remount\n";
        unmount_array();
    }
    return;
}

sub audit_read_only {
    print "== audit is read-only on persistent state\n";
    {
        my @files = qw(muxfs.conf state.db meta.db assign.db);
        my %before;
        for my $d ( $dev_a, $dev_b ) {
            my $db = slurp("$d/.muxfs/state.db");
            my @f =
              defined($db) && length($db) == 40 ? unpack( "Q<5", $db ) : ();
            print "diag: pre-audit $d seq=$f[0] mounted=$f[1] working=$f[2] "
              . "restoring=$f[3] degraded=$f[4]\n";
        }
        my ( $aout, $ast ) =
          capture( "/bin/sh", "-c", "$EMUXFS audit $dev_a $dev_b 2>&1" );
        print "diag: audit out: @$aout (status " . ( $ast >> 8 ) . ")\n";
        for my $d ( $dev_a, $dev_b ) {
            for my $f (@files) {
                $before{"$d/$f"} = slurp("$d/.muxfs/$f");
            }
        }
        must_run( "audit (clean)", $EMUXFS, "audit", $dev_a, $dev_b );
        for my $d ( $dev_a, $dev_b ) {
            for my $f (@files) {
                my $after = slurp("$d/.muxfs/$f");
                fail("audit modified $f on $d")
                  unless defined( $before{"$d/$f"} )
                  && defined($after)
                  && $before{"$d/$f"} eq $after;
            }
        }
    }
    return;
}

sub audit_corruption {
    print "== audit detects corruption\n";
    open( my $cfh, ">>", "$dev_a/post" ) or fail("corrupt post: $!");
    print {$cfh} "corrupt\n";
    close($cfh) or fail("corrupt post: $!");
    my ( $audit_lines, $audit_st ) =
      capture( $EMUXFS, "audit", $dev_a, $dev_b );
    if ( $audit_st != 0 ) {
        fail( "audit exited " . ( $audit_st >> 8 ) );
    }
    else {
        my $expected = "$dev_a/post";
        my $found    = first { $_ eq $expected } @{$audit_lines};
        fail("audit did not report $expected") unless $found;
    }
    return;
}

sub heal_repairs {
    print "== heal repairs corruption\n";
    must_run( "heal", $EMUXFS, "heal", $dev_a, $dev_b );
    {
        for my $d ( $dev_a, $dev_b ) {
            my $db = slurp("$d/.muxfs/state.db");
            if ( defined($db) && length($db) == 40 ) {
                my @f = unpack( "Q<5", $db );
                print "diag: $d seq=$f[0] mounted=$f[1] working=$f[2] "
                  . "restoring=$f[3] degraded=$f[4]\n";
            }
            else {
                print "diag: $d state.db unreadable\n";
            }
        }
    }
    fail("heal did not converge")
      if compare( "$dev_a/post", "$dev_b/post" ) != 0;
    must_run( "audit after heal", $EMUXFS, "audit", $dev_a, $dev_b );
    return;
}

sub sync_replacement {
    print "== sync to a replacement mirror\n";
    must_run( "sync", $EMUXFS, "sync", $dev_c, $dev_a, $dev_b );
    fail("sync c != a") if compare( "$dev_c/post", "$dev_a/post" ) != 0;
    fail("sync c != b") if compare( "$dev_c/post", "$dev_b/post" ) != 0;
    return;
}

sub hard_links_refused {
    print "== hard links are refused\n";
    mount_array() or exit 1;

    # Creating a hard link through the filesystem must fail: emuxfs cannot
    # represent two names for one inode.
    if ( system( "ln", "$mp/post", "$mp/hard" ) == 0 ) {
        fail("hard link unexpectedly created through emuxfs");
        system( "rm", "-f", "$mp/hard" );
    }
    unmount_array();

    # A hard link introduced directly into a mirror must be detected by audit.
    must_run( "make direct hard link", "ln", "$dev_a/post",
        "$dev_a/post-hard" );
    {
        my ( $out, $st ) = capture( $EMUXFS, "audit", $dev_a, $dev_b );
        fail("audit accepted a hard-linked device") if $st == 0;
    }
    system( "rm", "-f", "$dev_a/post-hard" );
    must_run( "audit after hard link removal",
        $EMUXFS, "audit", $dev_a, $dev_b );
    return;
}

sub report_version {
    print "== version\n";
    must_run( "version", $EMUXFS, "version" );
    return;
}

# Use fresh arrays so a refused repair cannot affect the main regression cases.
sub intermediate_symlink_safety {
    print "== intermediate symlinks stay confined and preserve unrelated data\n";
    my @saved = ( $dev_a, $dev_b, $mp );
    $dev_a = "$sandbox/path-a";
    $dev_b = "$sandbox/path-b";
    $mp = "$sandbox/path-mp";
    make_path( $dev_a, $dev_b, $mp );
    must_run( "format path arrays", $EMUXFS, "format", "-a", "sha1",
        $dev_a, $dev_b ) or exit 1;
    mount_array() or exit 1;
    must_run( "create path directories", "mkdir", "$mp/branch-outside",
        "$mp/branch-inside" );
    must_run( "create unrelated directory", "mkdir", "$mp/unrelated" );
    for my $pair ( [ "$mp/branch-outside/child", "intended\n" ],
        [ "$mp/branch-inside/child", "intended\n" ],
        [ "$mp/unrelated/child", "sentinel\n" ],
        [ "$work/child", "outside\n" ] ) {
        open( my $fh, ">", $pair->[0] ) or die "create path fixture: $!";
        print {$fh} $pair->[1];
        close($fh) or die "close path fixture: $!";
    }
    run("sync");
    # Test both an invisible directory and another unveiled mirror directory.
    for my $case ( [ "branch-outside", $work ],
        [ "branch-inside", "$dev_b/unrelated" ] ) {
        my ( $branch, $target ) = @{$case};
        must_run( "stash real directory", "mv", "$dev_a/$branch",
            "$sandbox/stash-$branch" );
        must_run( "replace intermediate component", "ln", "-s", $target,
            "$dev_a/$branch" );
        my $got = slurp("$mp/$branch/child");
        fail("intermediate symlink exposed unrelated content")
          if defined($got) && $got ne "intended\n";
        # A refused write is acceptable; redirection into either sentinel is
        # not. Append avoids relying on a separate truncate callback.
        if ( open( my $fh, ">>", "$mp/$branch/child" ) ) {
            print {$fh} "probe\n" or fail("write path probe: $!");
            close($fh) or fail("close path probe: $!");
        }
        fail("outside sentinel changed")
          unless ( slurp("$work/child") // q{} ) eq "outside\n";
        fail("other mirror sentinel changed")
          unless ( slurp("$dev_b/unrelated/child") // q{} ) eq "sentinel\n";

    }
    unmount_array();
    ( $dev_a, $dev_b, $mp ) = @saved;
    return;
}

# Diverge one source through ordinary FUSE operations, never by editing state.
sub sync_source_revisions {
    print "== sync rejects sources at different revisions\n";
    my @saved = ( $dev_a, $dev_b, $mp );
    my $base = "$sandbox/source-revisions";
    my ( $older, $newer, $peer, $dest ) =
      map { "$base/$_" } qw(older newer peer dest);
    make_path( $older, $newer, $peer, $dest, "$base/mp" );
    must_run( "format revision fixture", $EMUXFS, "format", "-a", "md5",
        $older, $newer, $peer, $dest ) or return;
    my @private = qw(muxfs.conf state.db meta.db assign.db);
    my %before = map { $_ => slurp("$dest/.muxfs/$_") } @private;
    for my $alias ( $dest, "$dest/.", "$base/peer/../dest" ) {
        fail("sync accepted its own destination as a source")
          if run( $EMUXFS, "sync", $dest, $older, $alias ) == 0;
        for my $name (@private) {
            fail("rejected alias changed destination $name")
              unless defined( $before{$name} ) &&
              ( slurp("$dest/.muxfs/$name") // q{} ) eq $before{$name};
        }
    }
    ( $dev_a, $dev_b, $mp ) = ( $newer, $peer, "$base/mp" );
    if ( !mount_array() ) {
        exit 1; # Keep current globals for safe daemon cleanup.
    }
    must_run( "advance source revision", "touch", "$mp/new-revision" );
    unmount_array();
    ( $dev_a, $dev_b, $mp ) = @saved;
    fail("sync accepted different source revisions")
      if run( $EMUXFS, "sync", $dest, $older, $newer ) == 0;
    for my $name (@private) {
        fail("rejected sync changed destination $name")
          unless defined( $before{$name} ) &&
          ( slurp("$dest/.muxfs/$name") // q{} ) eq $before{$name};
    }
    fail("rejected sync created destination content") if -e "$dest/new-revision";
    must_run( "sync authoritative source", $EMUXFS, "sync", $dest, $newer );
    fail("single-source sync lost content") unless -f "$dest/new-revision";
    my ( $audit_out, $audit_status ) =
      capture( $EMUXFS, "audit", $dest, $newer );
    fail("authoritative recovery audit failed") if $audit_status != 0;
    fail("authoritative recovery audit reported corruption") if @{$audit_out};
    return;
}
