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
use PHPUnit\Framework\TestCase;
use StreamPollHandle;
use Swow\Coroutine;
use Time\Duration;

use function count;
use function fwrite;
use function microtime;
use function msleep;
use function stream_socket_pair;

use const STREAM_IPPROTO_IP;
use const STREAM_PF_UNIX;
use const STREAM_SOCK_STREAM;

/**
 * Mirrors how an asynchronous framework drives its event loop on top of Io\Poll.
 *
 * Such a loop keeps one Context alive, adds the streams it watches, and calls
 * wait() with the delay until its next timer. Other Swow coroutines must keep
 * running during that wait.
 *
 * @internal
 */
final class EventLoopTest extends TestCase
{
    /**
     * The loop waits on a stream while a coroutine sleeps, which is what a
     * framework does between two ticks.
     */
    public function testWaitLetsOtherCoroutinesRun(): void
    {
        $ticks = 0;
        Coroutine::run(static function () use (&$ticks): void {
            for ($i = 0; $i < 5; $i++) {
                msleep(20);
                $ticks++;
            }
        });

        [$read, $write] = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, STREAM_IPPROTO_IP);
        $context = new Context();
        $context->add(new StreamPollHandle($read), [Event::Read], null);

        $start = microtime(true);
        $watchers = $context->wait(Duration::fromMilliseconds(150));
        $elapsed = (microtime(true) - $start) * 1000;

        $this->assertCount(0, $watchers);
        $this->assertGreaterThanOrEqual(4, $ticks);
        $this->assertGreaterThanOrEqual(140, $elapsed);
    }

    /**
     * A ready stream wakes the loop, and the loop can read from it afterwards.
     */
    public function testReadableStreamWakesTheLoop(): void
    {
        [$read, $write] = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, STREAM_IPPROTO_IP);
        $context = new Context();
        $watcher = $context->add(new StreamPollHandle($read), [Event::Read], 'reader');

        Coroutine::run(static function () use ($write): void {
            msleep(30);
            fwrite($write, 'chunk');
        });

        $watchers = $context->wait(Duration::fromMilliseconds(1000));
        $this->assertCount(1, $watchers);
        $this->assertSame($watcher, $watchers[0]);
        $this->assertTrue($watchers[0]->hasTriggered(Event::Read));
        $this->assertSame('reader', $watchers[0]->getData());

        $this->assertSame('chunk', fread($read, 5));
    }

    /**
     * A loop that serves timers while waiting, as a framework does.
     */
    public function testTimersFireWhileTheLoopWaits(): void
    {
        [$read, $write] = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, STREAM_IPPROTO_IP);
        $context = new Context();
        $context->add(new StreamPollHandle($read), [Event::Read], null);

        $fired = [];
        Coroutine::run(static function () use (&$fired): void {
            foreach ([30, 60] as $delay) {
                msleep($delay);
                $fired[] = $delay;
            }
        });

        $watchers = $context->wait(Duration::fromMilliseconds(200));

        $this->assertCount(0, $watchers);
        $this->assertSame([30, 60], $fired);
    }

    /**
     * Several coroutines share one loop context. Each wait settles in turn.
     */
    public function testSeveralWaitersShareOneContext(): void
    {
        [$read, $write] = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, STREAM_IPPROTO_IP);
        $context = new Context();
        $context->add(new StreamPollHandle($read), [Event::Read], null);

        $observed = [];
        for ($i = 1; $i <= 3; $i++) {
            Coroutine::run(static function () use ($context, $i, &$observed): void {
                $watchers = $context->wait(Duration::fromMilliseconds(500));
                $observed[] = [$i, count($watchers)];
            });
        }

        Coroutine::run(static function () use ($write): void {
            msleep(40);
            fwrite($write, 'x');
        });

        msleep(300);

        $this->assertSame([[1, 1], [2, 1], [3, 1]], $observed);
    }

    /**
     * The loop keeps serving after one of its waiters is killed.
     */
    public function testLoopSurvivesAKilledWaiter(): void
    {
        [$read, $write] = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, STREAM_IPPROTO_IP);
        $context = new Context();
        $context->add(new StreamPollHandle($read), [Event::Read], null);

        $victim = Coroutine::run(static function () use ($context): void {
            $context->wait(Duration::fromMilliseconds(5000));
        });

        Coroutine::run(static function () use ($victim): void {
            msleep(30);
            $victim->kill();
        });

        msleep(100);
        $this->assertFalse($victim->isAlive());
        $this->assertCount(0, $context->wait(Duration::fromMilliseconds(50)));

        fwrite($write, 'x');
        $this->assertCount(1, $context->wait(Duration::fromMilliseconds(500)));
    }

    /**
     * A loop that arms a stream while it waits must see that stream, which is
     * how a framework starts watching a connection opened by another coroutine.
     */
    public function testWatcherAddedDuringWaitIsPolled(): void
    {
        [$read, $readPeer] = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, STREAM_IPPROTO_IP);
        [$lateRead, $lateWrite] = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, STREAM_IPPROTO_IP);
        $context = new Context();
        $context->add(new StreamPollHandle($read), [Event::Read], 'early');

        Coroutine::run(static function () use ($context, $lateRead, $lateWrite): void {
            msleep(40);
            $context->add(new StreamPollHandle($lateRead), [Event::Read], 'late');
            msleep(40);
            fwrite($lateWrite, 'x');
        });

        $start = microtime(true);
        $watchers = $context->wait(Duration::fromMilliseconds(600));

        $this->assertCount(1, $watchers);
        $this->assertSame('late', $watchers[0]->getData());
        $this->assertLessThan(400, (microtime(true) - $start) * 1000);
    }

    /**
     * Starting a watch during a wait must not extend the deadline the loop
     * asked for, so the wait still ends at the original deadline.
     */
    public function testRepollsKeepTheOriginalDeadline(): void
    {
        [$read, $readPeer] = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, STREAM_IPPROTO_IP);
        $context = new Context();
        $context->add(new StreamPollHandle($read), [Event::Read], null);

        $kept = [];
        Coroutine::run(static function () use ($context, &$kept): void {
            for ($i = 0; $i < 4; $i++) {
                msleep(40);
                $pair = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, STREAM_IPPROTO_IP);
                $context->add(new StreamPollHandle($pair[0]), [Event::Read], null);
                $kept[] = $pair;
            }
        });

        $start = microtime(true);
        $this->assertCount(0, $context->wait(Duration::fromMilliseconds(300)));
        $elapsed = (microtime(true) - $start) * 1000;

        /* four changes happen inside the first 160ms; restarting the timeout at
         * each would take well past 400ms */
        $this->assertGreaterThanOrEqual(280, $elapsed);
        $this->assertLessThan(400, $elapsed);
    }

    /**
     * Dropping the last watched stream wakes the loop, and the loop then honours
     * the deadline it asked for.
     */
    public function testWatcherRemovedDuringWaitWakesIt(): void
    {
        [$read, $readPeer] = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, STREAM_IPPROTO_IP);
        $context = new Context();
        $watcher = $context->add(new StreamPollHandle($read), [Event::Read], null);

        Coroutine::run(static function () use ($watcher): void {
            msleep(40);
            $watcher->remove();
        });

        $start = microtime(true);
        $this->assertCount(0, $context->wait(Duration::fromMilliseconds(200)));
        $elapsed = (microtime(true) - $start) * 1000;

        $this->assertGreaterThanOrEqual(180, $elapsed);
        $this->assertLessThan(400, $elapsed);
    }
}
