import re
import os
import argparse

def extract_ycsb_results(log_file_path, output_dir):
    """
    Parses a log file to extract YCSB results, tying them to their specific
    RR variant flag and workload argument.
    """
    if not os.path.exists(log_file_path):
        print(f"Error: File '{log_file_path}' not found.")
        return

    os.makedirs(output_dir, exist_ok=True)

    with open(log_file_path, 'r') as file:
        log_text = file.read()

    # Split the text into separate run blocks based on the docker run command
    # This ensures we pair the correct flags with the correct results
    run_blocks = re.split(r'Running command:\n(?=docker run)', log_text)

    extracted_count = 0

    for block in run_blocks:
        if not block.strip():
            continue
            
        # 1. Extract the YCSB workload argument
        workload_match = re.search(r'--ycsb-workload\s+(\w+)', block)
        if not workload_match:
            continue
        workload = workload_match.group(1)
        
        # 2. Extract the RR variant flag
        variant_match = re.search(r"Building with RR variant flag:\s+'([^']+)'", block)
        variant = variant_match.group(1) if variant_match else "unknown_variant"
        
        # Sanitize the variant string for safe filenames (e.g., changing <baseline> to baseline)
        variant_clean = re.sub(r'[<>:"/\\|?*]', '', variant)
        
        # 3. Extract the YCSB results block
        # Look for the start string and capture everything until the finish marker or end of string
        results_match = re.search(
            r'printing ycsb results to console\n(.*?)(?:\nFinish --- printing ycsb results to console|\n------Finished running------|\Z)', 
            block, 
            re.DOTALL
        )
        
        if results_match:
            results = results_match.group(1).strip()
            
            # Format the output filename based on the extracted metadata
            filename = f"ycsb_results_variant_{variant_clean}_workload_{workload}.txt"
            output_path = os.path.join(output_dir, filename)
            
            with open(output_path, 'w') as f:
                f.write(results)
                
            line_count = len(results.splitlines())
            print(f"Successfully extracted: {output_path} ({line_count} lines of results)")
            extracted_count += 1

    if extracted_count == 0:
        print("No YCSB results found in the provided log.")

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Extract YCSB result blocks from a server log.")
    parser.add_argument(
        "log_file",
        nargs="?",
        default="mpp.out.1.txt",
        help="Path to the input log file (default: mpp.out.1.txt)",
    )
    parser.add_argument(
        "output_dir",
        nargs="?",
        default=".",
        help="Directory to write extracted result files (default: current directory)",
    )

    args = parser.parse_args()
    
    # Run the extraction
    extract_ycsb_results(args.log_file, args.output_dir)