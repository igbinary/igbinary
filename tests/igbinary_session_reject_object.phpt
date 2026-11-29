--TEST--
The igbinary session serializer only accepts an array as the session data
--SKIPIF--
<?php
if (!extension_loaded('session')) {
	exit('skip session extension not loaded');
}

ob_start();
phpinfo(INFO_MODULES);
$str = ob_get_clean();

$array = explode("\n", $str);
$array = preg_grep('/^igbinary session support.*yes/', $array);
if (!$array) {
	exit('skip igbinary session handler not available');
}
?>
--INI--
session.serialize_handler=igbinary
session.use_cookies=0
session.cache_limiter=
--FILE--
<?php
class NullHandler implements SessionHandlerInterface {
    public function open($path, $name): bool { return true; }
    public function close(): bool { return true; }
    public function read($id): string { return ''; }
    public function write($id, $data): bool { return true; }
    public function destroy($id): bool { return true; }
    public function gc($max_lifetime): int { return 0; }
    public function create_sid() { return 'a'; }
    public function validateId($sid) { return true; }
}

class WithProperties {
    public $public = 'public';
    protected $protected = 'protected';
    private $private = 'private';
}

session_set_save_handler(new NullHandler(), false);

function decode($label, $value) {
    echo "-- $label\n";
    session_id('igbinarysessionrejectobject');
    session_start();
    var_dump(session_decode(igbinary_serialize($value)));
    var_dump($_SESSION);
    if (session_status() === PHP_SESSION_ACTIVE) {
        session_write_close();
    }
    $_SESSION = [];
}

decode('array', ['k' => 'v']);
decode('integer', 42);
decode('string', 'k');
// The properties of an object are not session variables
decode('stdClass', (object) ['imported' => 'value']);
decode('object', new WithProperties());
echo "Done\n";
?>
--EXPECTF--
-- array
bool(true)
array(1) {
  ["k"]=>
  string(1) "v"
}
-- integer

Warning: session_decode(): Failed to decode session object. Session has been destroyed in %s on line %d
bool(false)
array(0) {
}
-- string

Warning: session_decode(): Failed to decode session object. Session has been destroyed in %s on line %d
bool(false)
array(0) {
}
-- stdClass

Warning: session_decode(): Failed to decode session object. Session has been destroyed in %s on line %d
bool(false)
array(0) {
}
-- object

Warning: session_decode(): Failed to decode session object. Session has been destroyed in %s on line %d
bool(false)
array(0) {
}
Done
