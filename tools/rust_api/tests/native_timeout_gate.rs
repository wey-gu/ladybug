use lbug::{Connection, Database, Error, SystemConfig, Value};

#[test]
fn test_native_timeout_gate_can_be_cleared_before_worker_dispatch() -> anyhow::Result<()> {
    let root = tempfile::tempdir()?;
    let database = Database::new(
        root.path().join("gate.db"),
        SystemConfig::default().max_db_size(16 * 1024 * 1024 * 1024),
    )?;
    let connection = Connection::new(&database)?;
    connection.set_query_timeout(1);
    connection.arm_query_timeout_gate_for_testing(1_000)?;
    assert!(matches!(
        connection.query("RETURN ("),
        Err(Error::FailedQuery(ref message)) if message.contains("Parser exception")
    ));
    connection.clear_query_timeout_gate_for_testing();
    connection.set_query_timeout(0);
    assert_eq!(
        connection.query("RETURN 2")?.next(),
        Some(vec![Value::Int64(2)])
    );
    assert!(!connection.observed_query_timeout_gate_for_testing());
    Ok(())
}

#[test]
fn test_native_timeout_gate_survives_preparation_failure() -> anyhow::Result<()> {
    let root = tempfile::tempdir()?;
    let database = Database::new(
        root.path().join("gate.db"),
        SystemConfig::default().max_db_size(16 * 1024 * 1024 * 1024),
    )?;
    let connection = Connection::new(&database)?;
    connection.set_query_timeout(1);
    connection.arm_query_timeout_gate_for_testing(1_000)?;
    assert!(matches!(
        connection.query("RETURN ("),
        Err(Error::FailedQuery(ref message)) if message.contains("Parser exception")
    ));
    assert!(!connection.observed_query_timeout_gate_for_testing());
    assert!(matches!(
        connection.query("RETURN 1"),
        Err(Error::FailedQuery(ref message)) if message == "Interrupted."
    ));
    assert!(connection.observed_query_timeout_gate_for_testing());
    connection.set_query_timeout(0);
    assert_eq!(
        connection.query("RETURN 2")?.next(),
        Some(vec![Value::Int64(2)])
    );
    Ok(())
}

#[test]
fn test_native_timeout_gate_has_a_distinct_bounded_failure() -> anyhow::Result<()> {
    let root = tempfile::tempdir()?;
    let database = Database::new(
        root.path().join("gate.db"),
        SystemConfig::default().max_db_size(16 * 1024 * 1024 * 1024),
    )?;
    let connection = Connection::new(&database)?;
    connection.set_query_timeout(60_000);
    connection.arm_query_timeout_gate_for_testing(1)?;
    let outcome = connection.query("RETURN 1");
    assert!(
        matches!(outcome, Err(Error::FailedQuery(ref message)) if message.contains("test gate wait bound expired")),
        "fixture failure must be distinct from native interruption"
    );
    assert!(!connection.observed_query_timeout_gate_for_testing());
    connection.set_query_timeout(0);
    assert_eq!(
        connection.query("RETURN 2")?.next(),
        Some(vec![Value::Int64(2)])
    );
    Ok(())
}

#[test]
fn test_native_timeout_gate_is_connection_local_one_shot_and_preserves_recovery(
) -> anyhow::Result<()> {
    let root = tempfile::tempdir()?;
    let database = Database::new(
        root.path().join("gate.db"),
        SystemConfig::default().max_db_size(16 * 1024 * 1024 * 1024),
    )?;
    let first = Connection::new(&database)?;
    let other = Connection::new(&database)?;
    first.set_query_timeout(1);
    first.arm_query_timeout_gate_for_testing(1_000)?;
    // Arming the first connection must leave the other's execution ordinary.
    assert_eq!(other.query("RETURN 1")?.next(), Some(vec![Value::Int64(1)]));
    let outcome = first.query("RETURN 1");
    assert!(
        matches!(outcome, Err(Error::FailedQuery(ref message)) if message == "Interrupted."),
        "the registered worker must be interrupted by the actual native deadline"
    );
    assert!(
        first.observed_query_timeout_gate_for_testing(),
        "a timing-only interruption without the execution gate is insufficient"
    );
    first.clear_query_timeout_gate_for_testing();
    assert!(first.observed_query_timeout_gate_for_testing());
    first.set_query_timeout(0);
    assert_eq!(first.query("RETURN 2")?.next(), Some(vec![Value::Int64(2)]));
    first.query("CREATE NODE TABLE AfterGate(id INT64, PRIMARY KEY(id))")?;
    first.query("CREATE (:AfterGate {id:7})")?;
    assert_eq!(
        first.query("MATCH (n:AfterGate) RETURN n.id")?.next(),
        Some(vec![Value::Int64(7)])
    );
    Ok(())
}

#[test]
fn test_native_timeout_gate_refuses_invalid_bounds_and_unconfigured_deadline() -> anyhow::Result<()>
{
    let root = tempfile::tempdir()?;
    let database = Database::new(
        root.path().join("gate.db"),
        SystemConfig::default().max_db_size(16 * 1024 * 1024 * 1024),
    )?;
    let connection = Connection::new(&database)?;
    for invalid in [0, 30_001] {
        assert!(connection
            .arm_query_timeout_gate_for_testing(invalid)
            .is_err());
    }
    assert_eq!(
        connection.query("RETURN 1")?.next(),
        Some(vec![Value::Int64(1)])
    );
    connection.arm_query_timeout_gate_for_testing(1_000)?;
    let outcome = connection.query("RETURN 1");
    assert!(
        matches!(outcome, Err(Error::FailedQuery(ref message)) if message.contains("requires a query deadline"))
    );
    assert!(!connection.observed_query_timeout_gate_for_testing());
    assert_eq!(
        connection.query("RETURN 2")?.next(),
        Some(vec![Value::Int64(2)])
    );
    Ok(())
}
