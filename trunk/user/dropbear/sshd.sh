#!/bin/sh

dir_storage="/etc/storage/dropbear"
rsa_key="$dir_storage/rsa_host_key"
ecdsa_key="$dir_storage/ecdsa_host_key"
ed25519_key="$dir_storage/ed25519_host_key"

func_createkeys()
{
	rm -f "$rsa_key"
	rm -f "$ecdsa_key"
	rm -f "$ed25519_key"

	[ ! -d "$dir_storage" ] && mkdir -p -m 755 $dir_storage
	/usr/bin/dropbearkey -t rsa -f "$rsa_key"
	/usr/bin/dropbearkey -t ecdsa -f "$ecdsa_key"
	/usr/bin/dropbearkey -t ed25519 -f "$ed25519_key"
	chmod 600 "$rsa_key"
	chmod 600 "$ecdsa_key"
	chmod 600 "$ed25519_key"
}

func_checkkey()
{
	[ -f "$1" ] && /usr/bin/dropbearkey -y -f "$1" >/dev/null 2>&1
}

func_start()
{
	key_s=""
	key_4=""

	[ ! -d "$dir_storage" ] && mkdir -p -m 755 $dir_storage

	old_pattern="/etc/storage/dropbear_"
	for i in rsa_host_key ecdsa_host_key ; do
		[ -f "${old_pattern}_${i}" ] && mv -n "${old_pattern}_${i}" "$dir_storage/${i}"
	done

	if ! func_checkkey "$rsa_key" ; then
		func_createkeys
	fi

	if ! func_checkkey "$ecdsa_key" ; then
		rm -f "$ecdsa_key"
		/usr/bin/dropbearkey -t ecdsa -f "$ecdsa_key"
		chmod 600 "$ecdsa_key"
	fi

	if ! func_checkkey "$ed25519_key" ; then
		rm -f "$ed25519_key"
		/usr/bin/dropbearkey -t ed25519 -f "$ed25519_key"
		chmod 600 "$ed25519_key"
	fi

	if [ -n "$1" ] ; then
		key_s="-s"
	fi

	ip6_service=`nvram get ip6_service`
	if [ -z "$ip6_service" ] && [ -d /proc/sys/net/ipv6 ] ; then
		key_4="-4"
	fi

	/usr/sbin/dropbear -F -E $key_4 $key_s \
		-r "$rsa_key" -r "$ecdsa_key" -r "$ed25519_key" \
		2>&1 | logger -t dropbear &
	sleep 2

	if ! pidof dropbear >/dev/null 2>&1 ; then
		logger -t dropbear "dropbear failed to start, check host keys"
		return 1
	fi
}

func_stop()
{
	killall -q dropbear
}

case "$1" in
start)
	func_start $2 || exit 1
	;;
stop)
	func_stop
	;;
newkeys)
	func_createkeys
	;;
*)
	echo "Usage: $0 {start|stop|newkeys}"
	exit 1
	;;
esac

exit 0
