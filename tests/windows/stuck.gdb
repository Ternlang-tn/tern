# what a program that hangs is doing (run.sh): its threads, and in a debug build (-g) its workers,
# the sockets they know, and the tasks waiting on those
set pagination off
set confirm off
set print thread-events off
thread apply all bt 10
set $i = 0
while $i < tern_nw
  set $w = &tern_workers[$i]
  printf "worker %d: started %d sleeping %d notified %d cur %p lifo %p ready %p inbox %p timers %d runs %d asked %d\n", $i, $w->started, $w->sleeping, $w->notified, $w->cur, $w->lifo, $w->rh, $w->ih, $w->ntimers, (int)$w->nruns, $w->port.nreq
  set $i = $i + 1
end
set $c = 0
while $c < 24
  if tern_fds[$c]
    set $j = 0
    while $j < 1024
      set $f = &tern_fds[$c][$j]
      if $f->reg
        printf "socket %d: rready %d wready %d armed %d %d gen %u hup %d drained %d use %x reader %p writer %p\n", $c * 1024 + $j, $f->rready, $f->wready, $f->armed[0], $f->armed[1], $f->gen, $f->hup, $f->drained, $f->use, $f->rt, $f->wt
        if $f->rt
          p *$f->rt
        end
        if $f->wt
          p *$f->wt
        end
      end
      set $j = $j + 1
    end
  end
  set $c = $c + 1
end
# the bytes waiting to be read in each (FIONREAD), asked in the stopped process
set $c = 8
while $c < 10
  if tern_fds[$c]
    set $j = 0
    while $j < 1024
      if tern_fds[$c][$j].armed[0]
        set $r = ((int (*)(unsigned long long, long, void *))ioctlsocket)(($c * 1024 + $j - 8192) * 4, 0x4004667f, &tern_rr)
        printf "socket %d: status %d, %d bytes to read\n", $c * 1024 + $j, $r, tern_rr
      end
      set $j = $j + 1
    end
  end
  set $c = $c + 1
end
