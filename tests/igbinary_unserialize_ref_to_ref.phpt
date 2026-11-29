--TEST--
igbinary_unserialize of ref to ref should fail.
--SKIPIF--
--FILE--
<?php
// References to references are never emitted by igbinary_serialize()
var_dump(igbinary_unserialize("\x00\x00\x00\x02\x25\x25\x06\x01"));
?>
--EXPECTF--
Warning: igbinary_unserialize_zval: unexpected reference to a reference, position 5 in %s on line %d
NULL