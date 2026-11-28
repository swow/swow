--TEST--
swow_ssl: the peer name policy options decide how the common name is read
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if(!extension_loaded('openssl'), 'openssl extension is required');
skip_if(!Swow\Extension::isBuiltWith('openssl'), 'extension must be built with ssl');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;

$caFile = __DIR__ . '/peer_name_policy_ca.pem.tmp';
$cnOnlyFile = __DIR__ . '/peer_name_policy_cn.pem.tmp';
$sanFile = __DIR__ . '/peer_name_policy_san.pem.tmp';
$uriFile = __DIR__ . '/peer_name_policy_uri.pem.tmp';
$srvFile = __DIR__ . '/peer_name_policy_srv.pem.tmp';
$ipFile = __DIR__ . '/peer_name_policy_ip.pem.tmp';

/* Every certificate comes from one CA, so a single cafile verifies all of them.
 * Each one carries the name `cn-only.example.com` in its common name, and it
 * differs in the other names it presents */
$generator = new CertificateGenerator(false);
$generator->saveCaCert($caFile);
$generator->saveNewCertAsFileWithKey('cn-only.example.com', $cnOnlyFile, 'prime256v1', null, 'critical,serverAuth');
$generator->saveNewCertAsFileWithKey(
    'san.example.com', $sanFile, 'prime256v1', 'DNS:san.example.com', 'critical,serverAuth');
/* a URI-ID is a service identity, so the common name may not name the host */
$generator->saveNewCertAsFileWithKey('cn-only.example.com', $uriFile, 'prime256v1',
    'URI:https://uri.example.com', 'critical,serverAuth');
/* a SRV-ID is a service identity as well */
$generator->saveNewCertAsFileWithKey('cn-only.example.com', $srvFile, 'prime256v1',
    'otherName:1.3.6.1.5.5.7.8.7;UTF8:srv.example.com', 'critical,serverAuth');
/* an IP entry is not a service identity, so the common name still names the host */
$generator->saveNewCertAsFileWithKey('cn-only.example.com', $ipFile, 'prime256v1',
    'IP:127.0.0.1', 'critical,serverAuth');

function handshake(string $certFile, string $caFile, string $peerName, array $extra): string
{
    $serverContext = stream_context_create(['ssl' => [
        'local_cert' => $certFile,
        'local_pk' => $certFile,
        'verify_peer' => false,
        'crypto_method' => STREAM_CRYPTO_METHOD_TLSv1_2_SERVER,
    ]]);
    $server = stream_socket_server('tls://127.0.0.1:0', context: $serverContext);
    Coroutine::run(static function () use ($server): void {
        $connection = @stream_socket_accept($server, 1);
        if ($connection) {
            fclose($connection);
        }
    });
    $context = stream_context_create(['ssl' => $extra + [
        'cafile' => $caFile,
        'peer_name' => $peerName,
        'verify_peer' => true,
        'verify_peer_name' => true,
        'crypto_method' => STREAM_CRYPTO_METHOD_TLSv1_2_CLIENT,
    ]]);
    $client = @stream_socket_client('tls://' . stream_socket_get_name($server, false),
        timeout: 1, context: $context);
    if ($client === false) {
        return 'rejected';
    }
    fclose($client);
    return 'accepted';
}

/* The defaults follow PHP: the common name names a host when no subjectAltName
 * entry does */
echo 'cn_only_default=' . handshake($cnOnlyFile, $caFile, 'cn-only.example.com', []) . PHP_EOL;
echo 'cn_only_allow_cn_off=' . handshake($cnOnlyFile, $caFile, 'cn-only.example.com',
    ['peer_name_allow_cn' => false]) . PHP_EOL;
echo 'cn_only_wrong_name=' . handshake($cnOnlyFile, $caFile, 'other.example.com', []) . PHP_EOL;

/* A matching subjectAltName names the host under every policy */
echo 'san_default=' . handshake($sanFile, $caFile, 'san.example.com', []) . PHP_EOL;
echo 'san_allow_cn_off=' . handshake($sanFile, $caFile, 'san.example.com',
    ['peer_name_allow_cn' => false]) . PHP_EOL;

/* A certificate that presents a DNS-ID, a URI-ID or a SRV-ID is named by that
 * entry only, so the common name stays unread even when the caller allows it */
echo 'uri_cn_only=' . handshake($uriFile, $caFile, 'cn-only.example.com', []) . PHP_EOL;
echo 'srv_cn_only=' . handshake($srvFile, $caFile, 'cn-only.example.com', []) . PHP_EOL;
echo 'uri_cn_only_allow_cn_off=' . handshake($uriFile, $caFile, 'cn-only.example.com',
    ['peer_name_allow_cn' => false]) . PHP_EOL;

/* An IP entry is not a service identity, so the common name still names a host */
echo 'ip_san_cn=' . handshake($ipFile, $caFile, 'cn-only.example.com', []) . PHP_EOL;
echo 'ip_san_cn_allow_cn_off=' . handshake($ipFile, $caFile, 'cn-only.example.com',
    ['peer_name_allow_cn' => false]) . PHP_EOL;

/* The peer name policy only reads the name; a fingerprint mismatch still ends
 * the handshake whatever the policy allows */
echo 'wrong_name=' . handshake($cnOnlyFile, $caFile, 'wrong.example.com', []) . PHP_EOL;

/* A wildcard may fill part of the left-most label by default; the strict option
 * requires it to be the whole label, as RFC 9525 6.3 does */
$partialWildcardFile = __DIR__ . '/peer_name_policy_partial.pem.tmp';
$fullWildcardFile = __DIR__ . '/peer_name_policy_full.pem.tmp';
$generator->saveNewCertAsFileWithKey('w.example.com', $partialWildcardFile, 'prime256v1',
    'DNS:w*.example.com', 'critical,serverAuth');
$generator->saveNewCertAsFileWithKey('w.example.com', $fullWildcardFile, 'prime256v1',
    'DNS:*.example.com', 'critical,serverAuth');

echo 'partial_wildcard=' . handshake($partialWildcardFile, $caFile, 'www.example.com', []) . PHP_EOL;
echo 'partial_wildcard_strict=' . handshake($partialWildcardFile, $caFile, 'www.example.com',
    ['peer_name_strict_wildcard' => true]) . PHP_EOL;
echo 'full_wildcard_strict=' . handshake($fullWildcardFile, $caFile, 'www.example.com',
    ['peer_name_strict_wildcard' => true]) . PHP_EOL;
echo 'full_wildcard_deep=' . handshake($fullWildcardFile, $caFile, 'a.b.example.com', []) . PHP_EOL;

echo "Done\n";
?>
--CLEAN--
<?php
@unlink(__DIR__ . '/peer_name_policy_ca.pem.tmp');
@unlink(__DIR__ . '/peer_name_policy_cn.pem.tmp');
@unlink(__DIR__ . '/peer_name_policy_san.pem.tmp');
@unlink(__DIR__ . '/peer_name_policy_uri.pem.tmp');
@unlink(__DIR__ . '/peer_name_policy_srv.pem.tmp');
@unlink(__DIR__ . '/peer_name_policy_ip.pem.tmp');
@unlink(__DIR__ . '/peer_name_policy_partial.pem.tmp');
@unlink(__DIR__ . '/peer_name_policy_full.pem.tmp');
?>
--EXPECT--
cn_only_default=accepted
cn_only_allow_cn_off=rejected
cn_only_wrong_name=rejected
san_default=accepted
san_allow_cn_off=accepted
uri_cn_only=rejected
srv_cn_only=rejected
uri_cn_only_allow_cn_off=rejected
ip_san_cn=accepted
ip_san_cn_allow_cn_off=rejected
wrong_name=rejected
partial_wildcard=accepted
partial_wildcard_strict=rejected
full_wildcard_strict=accepted
full_wildcard_deep=rejected
Done
