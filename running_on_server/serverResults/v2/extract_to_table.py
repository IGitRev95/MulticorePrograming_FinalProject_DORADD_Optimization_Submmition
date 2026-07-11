import re
import csv

def extract_spawn_data(file_path):
    """
    Parses the log file to extract spawn values per docker run command.
    """
    results = []
    current_command = None
    current_spawns = []

    # Regular expression to match the spawn value lines
    spawn_pattern = re.compile(r'spawn\s+-\s+([\d.]+)\s+tx/s')

    with open(file_path, 'r', encoding='utf-8') as f:
        for line in f:
            line = line.strip()
            
            # Identify a new docker run command
            if line.startswith("docker run "):
                # Save the previous run's data if it exists
                if current_command is not None:
                    results.append({
                        "Docker Command": current_command,
                        "Spawn Values": current_spawns
                    })
                
                # Start tracking the new command
                current_command = line
                current_spawns = []
            
            # Extract the spawn values for the current command
            spawn_match = spawn_pattern.search(line)
            if spawn_match and current_command is not None:
                current_spawns.append(float(spawn_match.group(1)))

        # Append the final command block
        if current_command is not None:
            results.append({
                "Docker Command": current_command,
                "Spawn Values": current_spawns
            })
            
    return results

def print_as_table(data):
    """
    Prints the extracted data as a clean console table with separate columns.
    """
    if not data:
        print("No data extracted.")
        return

    # Find the maximum number of spawn values to create dynamic columns
    max_spawns = max(len(entry['Spawn Values']) for entry in data)
    
    # Create header
    header_config = f"{'Run Configuration (Workload & Flags)':<45}"
    header_spawns = " | ".join(f"Spawn {i+1:<8}" for i in range(max_spawns))
    print(f"{header_config} | {header_spawns}")
    print("-" * (48 + (11 * max_spawns)))
    
    for entry in data:
        cmd = entry['Docker Command']
        
        # Extract specific flags to make the table readable instead of printing the whole command string
        workload = re.search(r'--ycsb-workload\s+(\w+)', cmd)
        rr_flag = re.search(r'--rr-flag\s+(\S+)', cmd)
        
        workload_str = workload.group(1) if workload else "N/A"
        rr_flag_str = rr_flag.group(1) if rr_flag else "None"
        
        config_name = f"Workload: {workload_str}, RR-Flag: {rr_flag_str}"
        
        # Format the individual spawn values into their own columns
        spawn_vals = entry['Spawn Values']
        # Pad with empty strings if this row has fewer spawns than the max
        padded_spawns = spawn_vals + [""] * (max_spawns - len(spawn_vals))
        
        spawn_str = " | ".join(f"{val:<15.2f}" if isinstance(val, float) else f"{val:<15}" for val in padded_spawns)
        
        print(f"{config_name:<45} | {spawn_str}")

def export_to_csv(data, output_file='spawn_results.csv'):
    """
    Exports the data to a CSV file where each spawn value has its own column.
    """
    if not data:
        return

    # Find the maximum number of spawn values across all runs
    max_spawns = max(len(entry['Spawn Values']) for entry in data)

    with open(output_file, 'w', newline='', encoding='utf-8') as csvfile:
        writer = csv.writer(csvfile)
        
        # Write header: Docker Command, Spawn 1, Spawn 2, ...
        headers = ['Docker Command'] + [f'Spawn {i+1}' for i in range(max_spawns)]
        writer.writerow(headers)
        
        # Write rows
        for entry in data:
            row = [entry['Docker Command']]
            row.extend(entry['Spawn Values'])
            
            # If the current command has fewer spawns than the max, pad the rest of the row with empty strings
            padding = [''] * (max_spawns - len(entry['Spawn Values']))
            row.extend(padding)
            
            writer.writerow(row)
            
    print(f"\nData successfully exported to {output_file} with separate columns for each spawn.")

if __name__ == "__main__":
    log_file = 'mpp.out.1.txt'
    
    try:
        extracted_data = extract_spawn_data(log_file)
        print_as_table(extracted_data)
        export_to_csv(extracted_data)
    except FileNotFoundError:
        print(f"Error: Could not find the file '{log_file}'. Please check the path.")