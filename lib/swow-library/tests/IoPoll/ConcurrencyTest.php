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

use Io\Poll\Context;
use Io\Poll\Event;
use Io\Poll\Watcher;
use PHPUnit\Framework\TestCase;
use StreamPollHandle;
use Swow\Coroutine;
use Time\Duration;

use function array_map;
use function fread;
use function fwrite;
use function msleep;
use function stream_socket_pair;

use const STREAM_IPPROTO_IP;
use const STREAM_PF_UNIX;
use const STREAM_SOCK_STREAM;

/**
 * Covers loop dispatch when several streams and several contexts are in use.
 *
 * A framework may keep more than one poll context alive, and each context
 * reports only the streams it watches itself.
 *
 * @internal
 */
final class ConcurrencyTest extends TestCase
{
    /**
     * One wait reports every ready stream with the watcher it belongs to.
     */
    public function testSeveralStreamsDispatchToTheirWatchers(): void
    {
        [$readA, $writeA] = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, STREAM_IPPROTO_IP);
        [$readB, $writeB] = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, STREAM_IPPROTO_IP);
        [$readC, $writeC] = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, STREAM_IPPROTO_IP);

        $context = new Context();
        $watcherA = $context->add(new StreamPollHandle($readA), [Event::Read], 'a');
        $watcherB = $context->add(new StreamPollHandle($readB), [Event::Read], 'b');
        $watcherC = $context->add(new StreamPollHandle($readC), [Event::Read], 'c');

        fwrite($writeA, 'a');
        fwrite($writeC, 'c');

        $watchers = $context->wait(Duration::fromMilliseconds(1000));

        $this->assertCount(2, $watchers);
        $this->assertEqualsCanonicalizing(
            ['a', 'c'],
            array_map(static fn(Watcher $watcher): mixed => $watcher->getData(), $watchers),
        );
        foreach ($watchers as $watcher) {
            $this->assertTrue($watcher->hasTriggered(Event::Read));
        }
        $this->assertContains($watcherA, $watchers);
        $this->assertContains($watcherC, $watchers);
        $this->assertNotContains($watcherB, $watchers);

        $this->assertSame('a', fread($readA, 1));
        $this->assertSame('c', fread($readC, 1));
        $this->assertCount(0, $context->wait(Duration::fromMilliseconds(50)));

        // The untouched stream still reports its own watcher once it has data.
        fwrite($writeB, 'b');
        $watchers = $context->wait(Duration::fromMilliseconds(1000));
        $this->assertCount(1, $watchers);
        $this->assertSame($watcherB, $watchers[0]);
        $this->assertSame('b', fread($readB, 1));
    }

    /**
     * Two contexts in one process wait independently, each one only serving its
     * own watchers.
     */
    public function testTwoContextsPollIndependently(): void
    {
        [$readA, $writeA] = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, STREAM_IPPROTO_IP);
        [$readB, $writeB] = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, STREAM_IPPROTO_IP);

        $contextA = new Context();
        $contextB = new Context();
        $watcherA = $contextA->add(new StreamPollHandle($readA), [Event::Read], 'context-a');
        $watcherB = $contextB->add(new StreamPollHandle($readB), [Event::Read], 'context-b');

        $readyA = [];
        $readyB = [];
        Coroutine::run(static function () use ($contextA, &$readyA): void {
            $readyA = $contextA->wait(Duration::fromMilliseconds(1000));
        });
        Coroutine::run(static function () use ($contextB, &$readyB): void {
            $readyB = $contextB->wait(Duration::fromMilliseconds(1000));
        });

        msleep(30);
        fwrite($writeB, 'b');
        msleep(40);
        fwrite($writeA, 'a');
        msleep(100);

        $this->assertCount(1, $readyA);
        $this->assertSame($watcherA, $readyA[0]);
        $this->assertTrue($readyA[0]->hasTriggered(Event::Read));
        $this->assertCount(1, $readyB);
        $this->assertSame($watcherB, $readyB[0]);
        $this->assertTrue($readyB[0]->hasTriggered(Event::Read));
        $this->assertSame('a', fread($readA, 1));
        $this->assertSame('b', fread($readB, 1));

        $this->assertCount(0, $contextA->wait(Duration::fromMilliseconds(50)));
        $this->assertCount(0, $contextB->wait(Duration::fromMilliseconds(50)));
    }
}
