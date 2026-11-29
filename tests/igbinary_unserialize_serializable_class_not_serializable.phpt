--TEST--
igbinary_unserialize() rejects Serializable data of an existing class that has no unserializer
--INI--
; php 8.1 deprecates using Serializable without __serialize/__unserialize. Suppress deprecations.
error_reporting=E_ALL & ~E_DEPRECATED
--FILE--
<?php
class Legacy implements Serializable {
    public $value;

    public function serialize() {
        return 'payload';
    }

    public function unserialize($data) {
        echo "Legacy::unserialize\n";
        $this->value = $data;
    }
}

// A class that does not implement Serializable, e.g. because it stopped doing so after the data was written.
class Modern {
    public $value = 'default';
}

$legacy = new Legacy();
$value = ['before', $legacy, 'after', $legacy];

// The data was written by Serializable::serialize(), but names a class without Serializable::unserialize().
// Only a missing or disallowed class is restored without its data, as an incomplete object.
// unserialize() fails here too in php 8.6. In php 8.4 it creates a Modern object without the data.
var_dump(igbinary_unserialize(str_replace('Legacy', 'Modern', igbinary_serialize($value))));
?>
--EXPECTF--
Warning: Class Modern has no unserializer in %s on line %d
NULL
