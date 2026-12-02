CREATE TABLE IF NOT EXISTS slg_world_memberships (
    pool_id VARBINARY(64) NOT NULL,
    account VARBINARY(64) NOT NULL,
    room VARBINARY(16) NOT NULL,
    PRIMARY KEY (pool_id, account)
) ENGINE=InnoDB;
