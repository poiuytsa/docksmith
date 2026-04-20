#!/bin/sh
# Docksmith sample app
# Demonstrates: ENV, WORKDIR, COPY, and isolation verification.

echo "========================================"
echo "  Docksmith Sample App"
echo "========================================"
echo ""
echo "${GREETING}, World!"
echo ""
echo "App version : ${APP_VERSION}"
echo "Working dir : $(pwd)"
echo ""
echo "--- config.txt ---"
cat /app/config.txt
echo ""
echo "--- built_at.txt ---"
cat /app/built_at.txt
echo ""

# Isolation test: write a file inside the container.
# After the container exits this MUST NOT exist on the host.
TESTFILE="/tmp/isolation_test_$$"
echo "Writing isolation test file: ${TESTFILE}"
echo "should not appear on host" > "${TESTFILE}"
echo "File written inside container."
echo ""
echo "Done. Exiting cleanly."
