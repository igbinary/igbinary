--TEST--
Integer keys of $_SESSION are kept when the session is read back with the igbinary session serializer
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
// Keeps the session in memory, so that the test doesn't depend on the file system.
class MemoryHandler implements SessionHandlerInterface {
    public $data = '';
    public function open($path, $name): bool { return true; }
    public function close(): bool { return true; }
    public function read($id): string { return $this->data; }
    public function write($id, $data): bool { $this->data = $data; return true; }
    public function destroy($id): bool { $this->data = ''; return true; }
    public function gc($max_lifetime): int { return 0; }
    public function create_sid() { return 'a'; }
    public function validateId($sid) { return true; }
}

$handler = new MemoryHandler();
session_set_save_handler($handler, false);
session_id('igbinarysessionintegerkeys');

session_start();
$_SESSION[0] = 'zero';
$_SESSION['name'] = 'string key';
$_SESSION[-3] = 'negative';
// PHP converts this key to the integer 42
$_SESSION['42'] = 'numeric string';
session_write_close();

echo "written:\n";
var_dump(igbinary_unserialize($handler->data));

$_SESSION = [];
session_start();
echo "read:\n";
var_dump($_SESSION);
session_write_close();

// session_decode() adds to the current session
$_SESSION = [];
session_start();
$_SESSION = ['kept' => true];
var_dump(session_decode(igbinary_serialize([7 => 'seven', 'k' => 'v'])));
echo "decoded:\n";
var_dump($_SESSION);
session_destroy();
?>
--EXPECT--
written:
array(4) {
  [0]=>
  string(4) "zero"
  ["name"]=>
  string(10) "string key"
  [-3]=>
  string(8) "negative"
  [42]=>
  string(14) "numeric string"
}
read:
array(1) {
  ["name"]=>
  string(10) "string key"
}
bool(true)
decoded:
array(2) {
  ["kept"]=>
  bool(true)
  ["k"]=>
  string(1) "v"
}
