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

namespace Swow\Tests\IoPoll;

use Io\Poll\Backend;
use Io\Poll\Context;
use Io\Poll\Event;
use Io\Poll\FailedHandleAddException;
use PHPUnit\Framework\TestCase;
use StreamPollHandle;
use Swow\Coroutine;
use Time\Duration;

use function fclose;
use function feof;
use function fread;
use function fwrite;
use function msleep;
use function php_uname;
use function str_contains;
use function stream_socket_client;
use function Swow\TestUtils\createSocketPair;

use const PHP_OS_FAMILY;
use const STREAM_CLIENT_ASYNC_CONNECT;
use const STREAM_CLIENT_CONNECT;

/**
 * Covers how a framework maps its watcher registry onto Io\Poll watchers.
 *
 * A driver adds a watcher per stream, updates its interest when callbacks are
 * enabled or disabled, and retires it once the stream is closed.
 *
 * @internal
 */
final class WatcherTest extends TestCase
{
    /**
     * A stream that the loop can write to without blocking is reported writable.
     */
    public function testWritableStreamIsReported(): void
    {
        [$read, $write] = createSocketPair();
        $context = new Context();
        $watcher = $context->add(new StreamPollHandle($write), [Event::Write], 'writer');

        $watchers = $context->wait(Duration::fromMilliseconds(1000));

        $this->assertCount(1, $watchers);
        $this->assertSame($watcher, $watchers[0]);
        $this->assertTrue($watchers[0]->hasTriggered(Event::Write));
        $this->assertFalse($watchers[0]->hasTriggered(Event::Read));

        $watcher->remove();
    }

    /**
     * A failed non-blocking connect ends the watcher.
     *
     * epoll reports EPOLLERR for the socket, so the watcher sees Error. The
     * Windows AFD poll reports neither an error nor a disconnect for a
     * connection that was refused, so only Write arrives there. Either way the
     * driver must retire the watcher instead of polling it for writability
     * again and again.
     */
    public function testFailedConnectEndsTheWatcher(): void
    {
        $errno = $errstr = null;
        $refused = @stream_socket_client('127.0.0.1:1', $errno, $errstr, 1);
        if ($refused !== false) {
            fclose($refused);
            $this->markTestSkipped('Expected 127.0.0.1:1 to refuse connections');
        }

        $connecting = @stream_socket_client(
            '127.0.0.1:1',
            $errno,
            $errstr,
            0,
            STREAM_CLIENT_CONNECT | STREAM_CLIENT_ASYNC_CONNECT,
        );
        if ($connecting === false) {
            $this->markTestSkipped("Unable to start an asynchronous connect: {$errstr}");
        }

        $context = new Context();
        $watcher = $context->add(new StreamPollHandle($connecting), [Event::Write], 'connecting');

        $watchers = $context->wait(Duration::fromMilliseconds(2000));

        $this->assertCount(1, $watchers);
        $this->assertSame($watcher, $watchers[0]);
        if ($context->getBackend() === Backend::Epoll) {
            /* epoll carries the connection error for the descriptor */
            $this->assertTrue($watchers[0]->hasTriggered(Event::Error));
        } else {
            /* kqueue, Event Ports, and the Windows AFD poll report the refused
             * connection as writable without setting an error flag */
            $this->assertTrue($watchers[0]->hasTriggered(Event::Write));
        }

        $watcher->remove();
    }

    /**
     * When the peer closes its side, the watcher reports a hangup instead of
     * waiting for data that will never arrive.
     */
    public function testPeerCloseReportsHangUp(): void
    {
        [$read, $write] = createSocketPair();
        $context = new Context();
        $watcher = $context->add(new StreamPollHandle($read), [Event::Read], 'reader');

        fclose($write);

        $watchers = $context->wait(Duration::fromMilliseconds(1000));

        $this->assertCount(1, $watchers);
        $this->assertSame($watcher, $watchers[0]);
        if (PHP_OS_FAMILY === 'Solaris' && !str_contains(php_uname('v'), 'illumos')) {
            $this->assertTrue($watchers[0]->hasTriggered(Event::Read));
        } else {
            $this->assertTrue($watchers[0]->hasTriggered(Event::HangUp));
        }
        $this->assertSame('', fread($read, 1));
        $this->assertTrue(feof($read));

        $watcher->remove();
        $this->assertCount(0, $context->wait(Duration::fromMilliseconds(50)));
    }

    /**
     * A watcher removed while the loop is blocked is not reported afterwards.
     */
    public function testRemovedWatcherStopsBeingReported(): void
    {
        [$read, $write] = createSocketPair();
        $context = new Context();
        $watcher = $context->add(new StreamPollHandle($read), [Event::Read], 'removed');

        Coroutine::run(static function () use ($watcher, $write): void {
            msleep(30);
            $watcher->remove();
            fwrite($write, 'x');
        });

        $this->assertCount(0, $context->wait(Duration::fromMilliseconds(300)));
        $this->assertFalse($watcher->isActive());

        // The pending data is still there, so a new watcher on the same stream
        // has to pick it up.
        $live = $context->add(new StreamPollHandle($read), [Event::Read], 'live');
        $watchers = $context->wait(Duration::fromMilliseconds(1000));
        $this->assertCount(1, $watchers);
        $this->assertSame($live, $watchers[0]);
        $this->assertSame('x', fread($read, 1));
    }

    /**
     * Interest can be switched between reading and writing without re-adding
     * the watcher, which is how a driver tracks read and write callbacks.
     */
    public function testModifyEventsSwitchesInterest(): void
    {
        [$read, $write] = createSocketPair();
        $context = new Context();
        $watcher = $context->add(new StreamPollHandle($read), [Event::Read], 'switch');

        $this->assertSame([Event::Read], $watcher->getWatchedEvents());
        $this->assertCount(0, $context->wait(Duration::fromMilliseconds(50)));

        $watcher->modifyEvents([Event::Write]);
        $this->assertSame([Event::Write], $watcher->getWatchedEvents());

        $watchers = $context->wait(Duration::fromMilliseconds(1000));
        $this->assertCount(1, $watchers);
        $this->assertTrue($watchers[0]->hasTriggered(Event::Write));

        // Data arriving on the stream must not be reported while only writing
        // is watched.
        fwrite($write, 'x');
        $watchers = $context->wait(Duration::fromMilliseconds(200));
        $this->assertCount(1, $watchers);
        $this->assertFalse($watchers[0]->hasTriggered(Event::Read));

        $watcher->modifyEvents([Event::Read]);
        $watchers = $context->wait(Duration::fromMilliseconds(1000));
        $this->assertCount(1, $watchers);
        $this->assertTrue($watchers[0]->hasTriggered(Event::Read));
        $this->assertSame('x', fread($read, 1));
    }

    /**
     * A one-shot watcher reports once and is disarmed, staying registered for a
     * later modify, which is how the core implementation behaves.
     */
    public function testOneShotWatcherIsDisarmedAfterTrigger(): void
    {
        [$read, $write] = createSocketPair();
        $context = new Context();
        try {
            $watcher = $context->add(new StreamPollHandle($read), [Event::Read, Event::OneShot], 'once');
        } catch (FailedHandleAddException) {
            $this->markTestSkipped('The backend does not support one-shot watchers');
        }
        $this->assertContains(Event::OneShot, $watcher->getWatchedEvents());

        fwrite($write, 'x');

        $watchers = $context->wait(Duration::fromMilliseconds(1000));
        $this->assertCount(1, $watchers);
        $this->assertSame($watcher, $watchers[0]);
        $this->assertTrue($watchers[0]->hasTriggered(Event::Read));
        $this->assertTrue($watcher->isActive());
        $this->assertSame('x', fread($read, 1));

        /* a disarmed one shot is not reported again, even though it stays added */
        fwrite($write, 'y');
        $this->assertCount(0, $context->wait(Duration::fromMilliseconds(100)));

        /* and a modify arms it again */
        $watcher->modifyEvents([Event::Read, Event::OneShot]);
        $watchers = $context->wait(Duration::fromMilliseconds(300));
        $this->assertCount(1, $watchers);
        $this->assertSame('y', fread($read, 1));
    }
}
