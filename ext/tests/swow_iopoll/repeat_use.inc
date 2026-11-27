<?php

/**
 * This file is part of Swow
 *
 * @link    https://github.com/swow/swow
 * @contact twosee <twosee@php.net>
 *
 * For the full copyright and license information,
 * please view the LICENSE file that was distributed with this source code
 */

declare(strict_types=1);

/* A separate request that reports whether the Io\Poll classes work in it. Run
 * as a new process, or inside a thread, so that the request globals start fresh
 * and nothing the previous request created can be reused. */

[$read, $write] = stream_socket_pair(
    PHP_OS_FAMILY === 'Windows' ? STREAM_PF_INET : STREAM_PF_UNIX,
    STREAM_SOCK_STREAM,
    STREAM_IPPROTO_IP
);
$context = new Io\Poll\Context();
$watcher = $context->add(new StreamPollHandle($read), [Io\Poll\Event::Read], 'probe');
$events = array_map(static fn($event): string => $event->name, $watcher->getWatchedEvents());
fclose($read);
fclose($write);

echo $events === ['Read'] ? 'ok' : 'wrong:' . implode(',', $events);
