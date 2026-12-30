package t::Util;

use strict;
use warnings;
use Errno qw(EINTR);
use IO::Select;
use IPC::Open3 qw(open3);
use Symbol qw(gensym);

use base qw(Exporter);
our @EXPORT = qw(
    build_bin
    clean_vultitap_env
    make_loopback_cert
    run_prog
);

sub build_bin {
    my ($name) = @_;
    my $dir = $ENV{BUILD_DIR};
    $dir = 'build' if !defined $dir || $dir eq '';
    return "$dir/$name";
}

sub clean_vultitap_env {
    for my $k (keys %ENV) {
        delete $ENV{$k} if $k =~ /^VULTITAP_/;
    }
}

sub run_prog {
    my @cmd = @_;
    if ($ENV{RUN}) {
        unshift @cmd, split ' ', $ENV{RUN};
    }
    open local *INPUT_COPY, '<&', \*STDIN
        or die "run_prog '@cmd' stdin duplication failed: $!\n";
    my $error_pipe = gensym;
    my $pid = open3('<&INPUT_COPY', my $output_pipe, $error_pipe, @cmd);
    binmode $output_pipe;
    binmode $error_pipe;
    my $output_fd = fileno($output_pipe);
    my $selector = IO::Select->new($output_pipe, $error_pipe);
    my ($stderr, $stdout) = ('', '');
    while ($selector->count) {
        for my $pipe ($selector->can_read) {
            my $count = sysread($pipe, my $chunk, 65536);
            if (!defined $count) {
                next if $! == EINTR;
                die "run_prog '@cmd' output read failed: $!\n";
            }
            if ($count == 0) {
                $selector->remove($pipe);
                close $pipe;
            } elsif (fileno($pipe) == $output_fd) {
                $stdout .= $chunk;
            } else {
                $stderr .= $chunk;
            }
        }
    }
    my $waited;
    do { $waited = waitpid($pid, 0); } while ($waited < 0 && $! == EINTR);
    die "run_prog '@cmd' wait failed: $!\n" if $waited != $pid;
    my $exit_code = $?;
    die "run_prog '@cmd' failed with status $exit_code\n$stderr\n$stdout"
        if $exit_code != 0;
    return ($stderr, $stdout);
}

sub make_loopback_cert {
    my ($dir, $cn) = @_;
    $cn ||= 'Vultitap loopback';
    my $crt = "$dir/peer.crt";
    my $key = "$dir/peer.key";
    run_prog(
        'openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes',
        '-days', '2', '-subj', "/CN=$cn",
        '-addext', 'subjectAltName=IP:127.0.0.1',
        '-keyout', $key, '-out', $crt,
    );
    return ($crt, $key);
}

1;
