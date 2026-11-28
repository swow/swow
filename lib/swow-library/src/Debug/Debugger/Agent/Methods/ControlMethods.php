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

namespace Swow\Debug\Debugger\Agent\Methods;

use Swow\Channel;
use Swow\ChannelException;
use Swow\Coroutine;
use Swow\Debug\Debugger\Agent\BreakpointBridge;
use Swow\Debug\Debugger\Agent\MethodRegistry;
use Swow\Debug\Debugger\Agent\Session;
use Swow\Debug\Debugger\DebuggerException;
use Swow\Debug\Debugger\DebuggerLevel;
use Throwable;

use function in_array;
use function is_array;

/**
 * Methods that change execution. They are all audited (expressions included).
 *
 * | method              | acts on                         | notes                                            |
 * | coroutine.pause     | one coroutine                   | others keep running; resumed when session ends  |
 * | coroutine.evaluate  | a frame of a coroutine          | no switches allowed, IO in the expression fails |
 * | coroutine.execute   | a new coroutine                 | may do IO (old `exec`), killed on timeout       |
 * | coroutine.killAll   | every coroutine but the agent's | old `killall`                                    |
 * | process.shutdown    | the process                     | replies first, then kills all and exits         |
 */
final class ControlMethods extends AbstractMethods
{
    public function register(MethodRegistry $registry): void
    {
        $registry
            ->register('breakpoint.set', DebuggerLevel::INSPECT, [$this, 'breakpointSet'])
            ->register('breakpoint.remove', DebuggerLevel::INSPECT, [$this, 'breakpointRemove'])
            ->register('breakpoint.clear', DebuggerLevel::INSPECT, [$this, 'breakpointClear'])
            ->register('coroutine.pause', DebuggerLevel::CONTROL, [$this, 'coroutinePause'])
            ->register('coroutine.resume', DebuggerLevel::CONTROL, [$this, 'coroutineResume'])
            ->register('coroutine.step', DebuggerLevel::CONTROL, [$this, 'coroutineStep'])
            ->register('coroutine.evaluate', DebuggerLevel::CONTROL, [$this, 'coroutineEvaluate'])
            ->register('coroutine.execute', DebuggerLevel::CONTROL, [$this, 'coroutineExecute'])
            ->register('coroutine.kill', DebuggerLevel::CONTROL, [$this, 'coroutineKill'])
            ->register('coroutine.killAll', DebuggerLevel::CONTROL, [$this, 'coroutineKillAll'])
            ->register('process.shutdown', DebuggerLevel::CONTROL, [$this, 'processShutdown']);
    }

    /**
     * @param array<string, mixed> $params see BreakpointBridge::add()
     * @return array<string, mixed>
     */
    public function breakpointSet(Session $session, array $params): array
    {
        $this->agent->requireLevel($session, BreakpointBridge::requiredLevel($params));

        return $this->agent->getBreakpoints()->add($session, $params);
    }

    /**
     * @param array<string, mixed> $params breakpointId
     * @return array{removed: bool}
     */
    public function breakpointRemove(Session $session, array $params): array
    {
        return ['removed' => $this->agent->getBreakpoints()->remove($session, self::int($params, 'breakpointId'))];
    }

    /**
     * Remove the breakpoints of this session.
     *
     * @param array<string, mixed> $params
     * @return array{removed: int}
     */
    public function breakpointClear(Session $session, array $params): array
    {
        return ['removed' => $this->agent->getBreakpoints()->clear($session)];
    }

    /**
     * @param array<string, mixed> $params id, leaseSeconds
     * @return array<string, mixed>
     */
    public function coroutinePause(Session $session, array $params): array
    {
        $coroutine = $this->agent->getInspector()->getForControl(self::int($params, 'id'));
        $result = $this->agent->getBreakpoints()->pause($session, $coroutine, self::optionalInt($params, 'leaseSeconds'));
        $resources = $this->agent->getInspector()->resources();
        if ($resources !== null) {
            // what the paused coroutine keeps busy, so the client can warn about connection pools
            $holds = [];
            foreach ($resources as $resource) {
                if (in_array($coroutine->getId(), $resource['owners'] ?? [], true)) {
                    $holds[] = ['id' => $resource['id'], 'label' => $resource['label'] ?? null, 'peer' => $resource['peer'] ?? null];
                }
            }
            $result['holds'] = $holds;
        }

        return ['id' => $coroutine->getId()] + $result;
    }

    /**
     * @param array<string, mixed> $params id
     * @return array{id: int, resumed: bool}
     */
    public function coroutineResume(Session $session, array $params): array
    {
        $coroutine = $this->agent->getInspector()->getForControl(self::int($params, 'id'));

        return ['id' => $coroutine->getId(), 'resumed' => $this->agent->getBreakpoints()->resume($session, $coroutine)];
    }

    /**
     * Returns at once; the stop arrives as a coroutine.paused event.
     *
     * @param array<string, mixed> $params id, kind (into|over|out)
     * @return array{id: int, stepping: bool}
     */
    public function coroutineStep(Session $session, array $params): array
    {
        $coroutine = $this->agent->getInspector()->getForControl(self::int($params, 'id'));
        $kind = self::string($params, 'kind', 'over');

        return ['id' => $coroutine->getId(), 'stepping' => $this->agent->getBreakpoints()->step($session, $coroutine, $kind)];
    }

    /**
     * Evaluate an expression in a frame of a coroutine (the old `print`).
     *
     * @param array<string, mixed> $params id, frame, expression, render
     * @return array<string, mixed>
     */
    public function coroutineEvaluate(Session $session, array $params): array
    {
        $coroutine = $this->agent->getInspector()->get(self::int($params, 'id'));
        if ($this->agent->isAgentCoroutine($coroutine)) {
            throw new DebuggerException('Can not evaluate in a coroutine of the debugger', DebuggerException::INVALID_PARAMS);
        }
        $frame = self::int($params, 'frame', 0, 0);
        $expression = self::string($params, 'expression');
        try {
            $value = $coroutine->eval($expression, $frame);
        } catch (Throwable $throwable) {
            throw self::evaluationFailed($throwable);
        }

        return ['value' => $this->agent->getRenderer()->render($value, self::array($params, 'render'))];
    }

    /**
     * Evaluate an expression in a new coroutine, where it may do IO (the old `exec`).
     *
     * @param array<string, mixed> $params expression, timeoutMs, render
     * @return array<string, mixed>
     */
    public function coroutineExecute(Session $session, array $params): array
    {
        $expression = self::string($params, 'expression');
        $timeoutMs = self::int($params, 'timeoutMs', 10000, 1, 600000);
        $channel = new Channel(1);
        $worker = Coroutine::run(static function () use ($expression, $channel): void {
            try {
                $channel->push([true, Coroutine::getCurrent()->eval($expression)]);
            } catch (Throwable $throwable) {
                $channel->push([false, $throwable]);
            }
        });
        try {
            [$ok, $value] = $channel->pop($timeoutMs);
        } catch (ChannelException) {
            if ($worker->isExecuting()) {
                $worker->kill();
            }

            throw new DebuggerException("Execution did not finish in {$timeoutMs} ms and was killed", DebuggerException::LIMIT_EXCEEDED, ['limit' => 'timeoutMs']);
        }
        if (!$ok) {
            throw self::evaluationFailed($value);
        }

        return ['coroutineId' => $worker->getId(), 'value' => $this->agent->getRenderer()->render($value, self::array($params, 'render'))];
    }

    /**
     * @param array<string, mixed> $params id or ids
     * @return array{killed: int[], missing: int[]}
     */
    public function coroutineKill(Session $session, array $params): array
    {
        $ids = isset($params['ids']) ? self::array($params, 'ids') : [self::int($params, 'id')];
        $inspector = $this->agent->getInspector();
        $killed = $missing = [];
        foreach ($ids as $id) {
            $id = (int) $id;
            try {
                $coroutine = $inspector->getForControl($id);
            } catch (DebuggerException $exception) {
                if ($exception->getErrorCode() !== DebuggerException::COROUTINE_NOT_FOUND) {
                    throw $exception;
                }
                $missing[] = $id;
                continue;
            }
            if ($coroutine === Coroutine::getMain()) {
                throw new DebuggerException('Killing the main coroutine is not supported, use process.shutdown', DebuggerException::INVALID_PARAMS);
            }
            $coroutine->kill();
            $killed[] = $id;
        }

        return ['killed' => $killed, 'missing' => $missing];
    }

    /**
     * Kill every coroutine except the agent's own, the caller and main (the old `killall`).
     *
     * @param array<string, mixed> $params
     * @return array{killed: int}
     */
    public function coroutineKillAll(Session $session, array $params): array
    {
        return ['killed' => $this->killAll()];
    }

    /**
     * Reply, then kill every coroutine and exit (the old `shutdown`).
     *
     * @param array<string, mixed> $params exitCode
     * @return array{shuttingDown: bool}
     */
    public function processShutdown(Session $session, array $params): array
    {
        $exitCode = self::int($params, 'exitCode', 0, 0, 255);
        $session->deferAfterResponse(function () use ($exitCode): void {
            $this->killAll();
            exit($exitCode);
        });

        return ['shuttingDown' => true];
    }

    protected function killAll(): int
    {
        $current = Coroutine::getCurrent();
        $main = Coroutine::getMain();
        $killed = 0;
        foreach (Coroutine::getAll() as $coroutine) {
            if ($coroutine === $current || $coroutine === $main || $this->agent->isAgentCoroutine($coroutine) || !$coroutine->isExecuting()) {
                continue;
            }
            try {
                $coroutine->kill();
                $killed++;
            } catch (Throwable) {
            }
        }

        return $killed;
    }

    protected static function evaluationFailed(mixed $throwable): DebuggerException
    {
        if (!$throwable instanceof Throwable) {
            return new DebuggerException('Evaluation failed', DebuggerException::EVALUATION_FAILED);
        }
        $data = ['exception' => ['class' => $throwable::class, 'message' => $throwable->getMessage(), 'file' => $throwable->getFile(), 'line' => $throwable->getLine()]];
        $previous = $throwable->getPrevious();
        if ($previous !== null && is_array($data['exception'])) {
            $data['exception']['previous'] = ['class' => $previous::class, 'message' => $previous->getMessage()];
        }

        return new DebuggerException('Evaluation failed: ' . $throwable->getMessage(), DebuggerException::EVALUATION_FAILED, $data);
    }
}
