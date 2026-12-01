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

use Swow\Debug\Debugger\Agent\MethodRegistry;
use Swow\Debug\Debugger\Agent\Session;
use Swow\Debug\Debugger\DebuggerAgent;
use Swow\Debug\Debugger\DebuggerException;
use Swow\Debug\Debugger\DebuggerLevel;
use Swow\Extension;
use Swow\Library;

use function array_keys;
use function class_exists;
use function explode;
use function function_exists;
use function is_string;
use function method_exists;
use function microtime;

use const PHP_VERSION;
use const PHP_ZTS;

/**
 * initialize, session.*, events.*
 *
 * Version rule: "major.minor". A different major is refused; within a major, clients
 * detect what exists through the methods and features maps instead of the minor number.
 */
final class SessionMethods extends AbstractMethods
{
    public const MAX_ELEVATION_SECONDS = 3600;

    public function register(MethodRegistry $registry): void
    {
        $registry
            ->register('initialize', null, [$this, 'initialize'])
            ->register('session.elevate', null, [$this, 'elevate'])
            ->register('session.info', DebuggerLevel::OBSERVE, [$this, 'info'])
            ->register('events.subscribe', DebuggerLevel::OBSERVE, [$this, 'subscribe'])
            ->register('events.unsubscribe', DebuggerLevel::OBSERVE, [$this, 'unsubscribe']);
    }

    /**
     * @param array<string, mixed> $params
     * @return array<string, mixed>
     */
    public function initialize(Session $session, array $params): array
    {
        if ($session->initialized) {
            throw new DebuggerException('Session is already initialized', DebuggerException::INVALID_REQUEST);
        }
        $version = self::string($params, 'protocolVersion', DebuggerAgent::PROTOCOL_VERSION);
        if ((int) explode('.', $version)[0] !== DebuggerAgent::PROTOCOL_MAJOR) {
            throw new DebuggerException(
                "Protocol version {$version} is not supported, the agent speaks " . DebuggerAgent::PROTOCOL_VERSION,
                DebuggerException::PROTOCOL_VERSION_MISMATCH,
                ['protocolVersion' => DebuggerAgent::PROTOCOL_VERSION]
            );
        }
        $client = self::array($params, 'client');
        $session->client = [
            'name' => is_string($client['name'] ?? null) ? $client['name'] : null,
            'version' => is_string($client['version'] ?? null) ? $client['version'] : null,
            'user' => is_string($client['user'] ?? null) ? $client['user'] : null,
        ];
        $session->reason = self::optionalString($params, 'reason');
        $session->initialized = true;
        foreach (self::array($params, 'events') as $topic) {
            if (is_string($topic)) {
                $this->addSubscription($session, $topic);
            }
        }
        $this->agent->getAudit()->log('session.open', $session->describe() + ['level' => $session->getLevel(), 'ceiling' => $session->ceiling]);
        $config = $this->agent->getConfig();
        $engine = $this->agent->getBreakpoints()->getStatus();

        return [
            'protocolVersion' => DebuggerAgent::PROTOCOL_VERSION,
            'sessionId' => $session->id,
            'server' => [
                'swowExtension' => class_exists(Extension::class) ? Extension::VERSION : null,
                'swowLibrary' => Library::VERSION,
                'php' => PHP_VERSION,
                'zts' => (bool) PHP_ZTS,
            ],
            'unit' => $this->agent->getUnit(),
            'transport' => $session->transport,
            'transports' => $this->agent->describeTransports(),
            'level' => ['current' => $session->getLevel(), 'ceiling' => $session->ceiling, 'requireElevation' => $session->requireElevation],
            'methods' => $this->agent->getRegistry()->getLevels(),
            'features' => [
                'waitReasons' => function_exists('Swow\Debug\getCoroutineSummaries'),
                'resources' => function_exists('Swow\Debug\getResources'),
                'watchdogEvents' => method_exists('Swow\Watchdog', 'getRecentEvents'),
                'profile' => function_exists('Swow\Debug\startProfiler'),
                'breakpoints' => (bool) $engine['available'],
            ],
            'breakpointEngine' => $engine,
            // shown once by `sdb` when it connects
            'warnings' => $this->agent->getBreakpoints()->getWarnings(),
            'limits' => [
                'maxMessageBytes' => $config->maxMessageBytes,
                'maxSessions' => $config->maxSessions,
                'maxEventQueue' => $config->maxEventQueue,
                'pauseLeaseSeconds' => $config->pauseLeaseSeconds,
            ],
            'notice' => 'Levels are a switch set by whoever starts the agent, not access control.',
        ];
    }

    /**
     * @param array<string, mixed> $params
     * @return array<string, mixed>
     */
    public function elevate(Session $session, array $params): array
    {
        $level = DebuggerLevel::assertValid(self::string($params, 'level'));
        if (!DebuggerLevel::allows($session->ceiling, $level)) {
            throw new DebuggerException(
                "Level {$level} is above the configured ceiling {$session->ceiling}",
                DebuggerException::LEVEL_CEILING,
                ['ceiling' => $session->ceiling]
            );
        }
        $reason = self::string($params, 'reason');
        $ttl = self::int($params, 'ttlSeconds', 300, 1, self::MAX_ELEVATION_SECONDS);
        $expiresAt = microtime(true) + $ttl;
        $session->elevate($level, $expiresAt);
        $session->reason = $reason;
        $this->agent->getAudit()->log('session.elevate', $session->describe() + ['level' => $level, 'ttlSeconds' => $ttl]);
        $this->agent->ensureHousekeeping();

        return ['level' => $level, 'expiresAt' => $expiresAt];
    }

    /**
     * @param array<string, mixed> $params
     * @return array<string, mixed>
     */
    public function info(Session $session, array $params): array
    {
        return [
            'sessionId' => $session->id,
            'transport' => $session->transport,
            'level' => ['current' => $session->getLevel(), 'ceiling' => $session->ceiling, 'expiresAt' => $session->elevationExpiresAt],
            'subscriptions' => array_keys($session->subscriptions),
            'pausedCoroutines' => $session->pausedCoroutines,
            'breakpoints' => array_keys($session->breakpoints),
            'methodCounts' => $session->methodCounts,
        ];
    }

    /**
     * @param array<string, mixed> $params
     * @return array{topics: string[]}
     */
    public function subscribe(Session $session, array $params): array
    {
        foreach (self::array($params, 'topics') as $topic) {
            if (!is_string($topic)) {
                throw new DebuggerException('topics must be strings', DebuggerException::INVALID_PARAMS);
            }
            $this->addSubscription($session, $topic);
        }

        return ['topics' => array_keys($session->subscriptions)];
    }

    /**
     * @param array<string, mixed> $params
     * @return array{topics: string[]}
     */
    public function unsubscribe(Session $session, array $params): array
    {
        foreach (self::array($params, 'topics') as $topic) {
            unset($session->subscriptions[(string) $topic]);
        }

        return ['topics' => array_keys($session->subscriptions)];
    }

    protected function addSubscription(Session $session, string $topic): void
    {
        $session->subscriptions[$topic] = true;
        if ($topic === 'watchdog.event' || $topic === '*') {
            $this->agent->resetWatchdogSequence();
            $this->agent->ensureHousekeeping();
        }
    }
}
